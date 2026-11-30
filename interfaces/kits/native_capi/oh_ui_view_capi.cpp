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

#include "oh_ui_capi_internal.h"

#include <components/ui_view.h>
#include <components/ui_view_group.h>
#include <components/root_view.h>
#include <components/ui_label.h>
#include <components/ui_arc_label.h>
#include <draw/draw_utils.h>
#include <cmath>

#include <algorithm>
#include <memory>
#include <limits>
#include <components/ui_button.h>
#include <components/ui_label_button.h>
#include <common/screen.h>
#include <components/ui_axis.h>
#include <components/ui_extend_image_view.h>
#include <components/ui_repeat_button.h>
#include <components/ui_image_view.h>
#include <components/ui_texture_mapper.h>
#include <components/ui_list.h>
#include <components/ui_canvas.h>
#include <components/ui_picker.h>
#include <components/ui_time_picker.h>
#include <components/ui_box_progress.h>
#include <components/ui_circle_progress.h>
#include <components/ui_slider.h>
#include <components/ui_edit_text.h>
#include <components/ui_dialog.h>
#include <components/ui_checkbox.h>
#include <components/ui_toggle_button.h>
#include <components/ui_swipe_view.h>
#include <components/ui_scroll_view.h>
#include <components/ui_surface_view.h>
#include <layout/flex_layout.h>
#include <layout/grid_layout.h>
#include <animator/animator.h>
#include <gfx_utils/diagram/common/paint.h>
#include <common/text.h>
#include <gfx_utils/color.h>
#include <gfx_utils/style.h>
#include <animator/easing_equation.h>
#include <events/key_event.h>
#include <dock/focus_manager.h>
#include <font/ui_font.h>
#include <font/ui_font_builder.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <climits>
#include <new>
#include <string>
#include <unordered_set>

#include "securec.h"

/* ===== Cross-TU helpers defined in oh_ui_core_ext.cpp =====
 * These forward declarations let the existing Toggle/EditText setters route
 * through the extension module so the new change-callback suppression
 * (Toggle) and the NUMBER-vs-NORMAL input-type echo (EditText) work without
 * duplicating adapter state. The definitions live in oh_ui_core_ext.cpp
 * (wired into the build by the coordinator). */
namespace OHOS {
namespace UiCapi {
/* G-04: programmatic toggle SetState; suppresses the change callback installed
 * via OH_UI_Toggle_SetOnChangeListener so only user-interaction flips notify. */
OH_UI_ErrCode SetToggleStateSuppressed(OH_UI_ViewHandle *handle, boolean state);
/* G-17: records the app-set EditText input type so the getter can return
 * NUMBER distinctly from NORMAL (native has no NUMBER on this baseline). */
void RecordEditTextInputType(OH_UI_ViewHandle *handle, OH_UI_InputType type);
} // namespace UiCapi
} // namespace OHOS

/* ===== Opaque type definitions ===== */

/* Kind tag recorded at create time so the wrapper can safely classify a
   handle without invoking a virtual on a non-UIView (UIDialog inherits
   HeapBase, not UIView, and is stored via reinterpret_cast; calling
   GetViewType() on it would be UB). */
enum OH_UI_HandleKind : uint8_t {
    OH_UI_KIND_NONE = 0,
    OH_UI_KIND_VIEW = 1,
    OH_UI_KIND_DIALOG = 2,
};

enum class CapiViewType : uint8_t {
    NONE,
    LABEL,
    IMAGE,
    EXTEND_IMAGE,
    X_AXIS,
    Y_AXIS,
    FLEX,
    GRID,
    SURFACE,
};

struct OH_UI_ViewHandle {
    OHOS::UIView *view = nullptr;
    bool ownsView = false;
    /* Stable copy of the view id set via OH_UI_View_SetViewId.
       The native UIView::SetViewId only stores the pointer, so the wrapper
       must own the buffer for the view's lifetime. Freed in OH_UI_View_Delete. */
    char *viewId = nullptr;
    /* Kind tag (see OH_UI_HandleKind). Default VIEW; Dialog_Create overrides.
       Default member initializers also guarantee stack temporaries created
       by adapter callbacks are zero-initialized (no garbage viewId). */
    uint8_t kind = OH_UI_KIND_VIEW;
    CapiViewType capiViewType = CapiViewType::NONE;
    OHOS::DirectionType flexDirection = OHOS::LAYOUT_HOR;
    /* Owned deep copy of picker item strings (gap #5 fix): SetValues borrows
       the caller array and Refresh re-reads it, so the wrapper must own the
       strings+array for the picker's lifetime. Null for non-picker views. */
    char **ownedPickerItems = nullptr;
    uint32_t ownedPickerItemCount = 0;
    /* Owned stable copies of sibling IDs used in AlignToSibling/LayoutToSibling.
       When CONFIG_DYNAMIC_LAYOUT==1, native AddRelativeInfo stores the raw
       pointer for later re-layout; the wrapper must own these strings for the
       view's lifetime. Freed in OH_UI_View_Delete. */
    char **ownedSiblingIds = nullptr;
    uint32_t ownedSiblingIdCount = 0;
    bool deleting = false;
    bool temporary = false;
    OHOS::UiCapi::ViewState *dialogState = nullptr;
    OHOS::UiCapi::ViewState *states[static_cast<unsigned>(OHOS::UiCapi::StateSlot::COUNT)] = {};
};

namespace OHOS {
namespace UiCapi {

UIView *GetView(const OH_UI_ViewHandle *handle)
{
    return handle != nullptr && handle->kind == OH_UI_KIND_VIEW && !handle->deleting ? handle->view : nullptr;
}

OH_UI_ViewHandle *AdoptView(UIView *view)
{
    if (view == nullptr) {
        return nullptr;
    }
    auto *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete view;
        return nullptr;
    }
    handle->view = view;
    handle->ownsView = true;
    return handle;
}

ViewState *GetState(const OH_UI_ViewHandle *handle, StateSlot slot)
{
    return GetView(handle) != nullptr ? handle->states[static_cast<unsigned>(slot)] : nullptr;
}

bool SetState(OH_UI_ViewHandle *handle, StateSlot slot, ViewState *state)
{
    if (GetView(handle) == nullptr || handle->temporary || GetState(handle, slot) != nullptr || state == nullptr) {
        return false;
    }
    handle->states[static_cast<unsigned>(slot)] = state;
    return true;
}

} // namespace UiCapi
} // namespace OHOS

struct OH_UI_Paint {
    OHOS::Paint paint;
};

struct OH_UI_Animator {
    OHOS::Animator *animator;
    OHOS::AnimatorCallback *callback;
    OHOS::UIView *boundView;
    OH_UI_AnimatorStopCallback stopCallback;
    bool ownsAnimator;
};

/* ===== Internal callback adapter classes ===== */

namespace {

/* Default picker row height (px). Native default is 0 -> blank wheel. */
constexpr int16_t DEFAULT_PICKER_ITEM_HEIGHT = 50;

/* Helper: convert uint32_t ARGB color to ColorType */
OHOS::ColorType UintToColorType(uint32_t color)
{
    OHOS::ColorType ct;
    ct.full = color;
    return ct;
}

/* Helper: pack RGBA to ColorType via GetColorFromRGBA */
OHOS::ColorType PackRGBA(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    return OHOS::Color::GetColorFromRGBA(r, g, b, a);
}

/* Click listener lives in oh_ui_core_ext.cpp (EventListenerState composite) so
 * the touchable_ invariant is shared across touch/long-press/drag/click. */

/* Animator frame callback: OH_UI_AnimatorFrameCallback(animator, view, elapsedMs) */
class CapiAnimatorFrameCallback : public OHOS::AnimatorCallback {
public:
    CapiAnimatorFrameCallback(OH_UI_AnimatorFrameCallback cb, OH_UI_Animator *animHandle)
        : cb_(cb), animHandle_(animHandle) {}
    ~CapiAnimatorFrameCallback() override = default;

    void Callback(OHOS::UIView *view) override
    {
        if (cb_ && animHandle_) {
            /* Zero-init via {} so viewId/kind/ownedPickerItems are not garbage
               (default member initializers make this safe even if a callback
               later calls SetViewId/Delete on this temporary). */
            OH_UI_ViewHandle viewHandle = {};
            viewHandle.view = view;
            viewHandle.ownsView = false;
            viewHandle.kind = OH_UI_KIND_VIEW;
            viewHandle.temporary = true;
            uint32_t elapsed = 0;
            if (animHandle_->animator != nullptr) {
                elapsed = animHandle_->animator->GetRunTime();
            }
            cb_(animHandle_, &viewHandle, elapsed);
        }
    }

    void OnStop(OHOS::UIView &view) override
    {
        if (animHandle_ && animHandle_->stopCallback) {
            animHandle_->stopCallback(animHandle_);
        }
    }

private:
    OH_UI_AnimatorFrameCallback cb_;
    OH_UI_Animator *animHandle_;
};

/* Slider event listener */
class CapiSliderEventListener : public OHOS::UiCapi::ViewState,
                                public OHOS::UISlider::UISliderEventListener {
public:
    explicit CapiSliderEventListener(OH_UI_ViewHandle *handle)
        : handle_(handle), slider_(static_cast<OHOS::UISlider *>(OHOS::UiCapi::GetView(handle))) {}
    ~CapiSliderEventListener() override = default;

    void SetChange(OH_UI_OnSliderCallback cb) { change_ = cb; }
    void SetRelease(OH_UI_OnSliderCallback cb) { release_ = cb; }

    void BeforeDelete() override
    {
        slider_->SetSliderEventListener(nullptr);
    }

    void OnChange(int32_t value) override
    {
        OH_UI_OnSliderCallback cb = change_;
        if (cb != nullptr) {
            cb(handle_, value);
        }
    }

    void OnRelease(int32_t value) override
    {
        OH_UI_OnSliderCallback cb = release_;
        if (cb != nullptr) {
            cb(handle_, value);
        }
    }

private:
    OH_UI_OnSliderCallback change_ = nullptr;
    OH_UI_OnSliderCallback release_ = nullptr;
    OH_UI_ViewHandle *handle_;
    OHOS::UISlider *slider_;
};

static CapiSliderEventListener *SliderListener(OH_UI_ViewHandle *handle, bool create)
{
    using namespace OHOS::UiCapi;
    auto *state = static_cast<CapiSliderEventListener *>(GetState(handle, StateSlot::WIDGET));
    if (state != nullptr || !create) {
        return state;
    }
    state = new (std::nothrow) CapiSliderEventListener(handle);
    if (state == nullptr) {
        return nullptr;
    }
    if (!SetState(handle, StateSlot::WIDGET, state)) {
        delete state;
        return nullptr;
    }
    static_cast<OHOS::UISlider *>(GetView(handle))->SetSliderEventListener(state);
    return state;
}

/* Edit text change listener */
class CapiEditTextChangeListener : public OHOS::UIEditText::OnChangeListener {
public:
    void SetCallback(OH_UI_OnChangeCallback cb) { cb_ = cb; }
    CapiEditTextChangeListener(OH_UI_OnChangeCallback cb, OH_UI_ViewHandle *handle)
        : cb_(cb), handle_(handle) {}
    ~CapiEditTextChangeListener() override = default;

    void OnChange(OHOS::UIView &view, const char *value) override
    {
        if (cb_) {
            cb_(handle_);
        }
    }

private:
    OH_UI_OnChangeCallback cb_;
    OH_UI_ViewHandle *handle_;
};

/* Checkbox change listener */
class CapiCheckboxChangeListener : public OHOS::UICheckBox::OnChangeListener {
public:
    void SetCallback(OH_UI_OnChangeCallback cb) { cb_ = cb; }
    CapiCheckboxChangeListener(OH_UI_OnChangeCallback cb, OH_UI_ViewHandle *handle)
        : cb_(cb), handle_(handle) {}
    ~CapiCheckboxChangeListener() override = default;

    bool OnChange(OHOS::UICheckBox::UICheckBoxState state) override
    {
        if (cb_) {
            cb_(handle_);
        }
        return true;
    }

private:
    OH_UI_OnChangeCallback cb_;
    OH_UI_ViewHandle *handle_;
};

/* Picker selected listener */
class CapiPickerSelectedListener : public OHOS::UIPicker::SelectedListener {
public:
    void SetCallback(OH_UI_OnSelectedCallback cb) { cb_ = cb; }
    CapiPickerSelectedListener(OH_UI_OnSelectedCallback cb, OH_UI_ViewHandle *handle)
        : cb_(cb), handle_(handle) {}
    ~CapiPickerSelectedListener() override = default;

    void OnPickerChanged(OHOS::UIPicker &picker) override
    {
        if (cb_) {
            cb_(handle_, static_cast<int32>(picker.GetSelected()));
        }
    }

private:
    OH_UI_OnSelectedCallback cb_;
    OH_UI_ViewHandle *handle_;
};

/* Swipe listener */
class CapiSwipeListener : public OHOS::UISwipeView::OnSwipeListener {
public:
    void SetCallback(OH_UI_OnSwipeCallback cb) { cb_ = cb; }
    CapiSwipeListener(OH_UI_OnSwipeCallback cb, OH_UI_ViewHandle *handle)
        : cb_(cb), handle_(handle) {}
    ~CapiSwipeListener() override = default;

    void OnSwipe(OHOS::UISwipeView &view) override
    {
        if (cb_) {
            cb_(handle_, static_cast<int32>(view.GetCurrentPage()));
        }
    }

private:
    OH_UI_OnSwipeCallback cb_;
    OH_UI_ViewHandle *handle_;
};

/* Scroll listener */
class CapiScrollListener : public OHOS::UIScrollView::OnScrollListener {
public:
    void SetCallback(OH_UI_OnScrollCallback cb) { cb_ = cb; }
    CapiScrollListener(OH_UI_OnScrollCallback cb, OH_UI_ViewHandle *handle)
        : cb_(cb), handle_(handle) {}
    ~CapiScrollListener() override = default;

    void OnScrollStart() override
    {
        if (cb_) {
            cb_(handle_, 1);
        }
    }

    void OnScrollEnd() override
    {
        if (cb_) {
            cb_(handle_, 0);
        }
    }

private:
    OH_UI_OnScrollCallback cb_;
    OH_UI_ViewHandle *handle_;
};

/* Dialog button click listener */
class CapiDialogButtonListener : public OHOS::UIView::OnClickListener {
public:
    void SetCallback(OH_UI_DialogButtonCallback cb) { cb_ = cb; }
    CapiDialogButtonListener(OH_UI_DialogButtonCallback cb, OH_UI_DialogButtonType type, OH_UI_ViewHandle *handle)
        : cb_(cb), type_(type), handle_(handle) {}
    ~CapiDialogButtonListener() override = default;

    bool OnClick(OHOS::UIView &view, const OHOS::ClickEvent &event) override
    {
        if (cb_) {
            cb_(handle_, type_);
        }
        return true;
    }

private:
    OH_UI_DialogButtonCallback cb_;
    OH_UI_DialogButtonType type_;
    OH_UI_ViewHandle *handle_;
};

/* Dialog cancel listener */
class CapiDialogCancelListener : public OHOS::UIView::OnClickListener {
public:
    void SetCallback(OH_UI_OnClickCallback cb) { cb_ = cb; }
    CapiDialogCancelListener(OH_UI_OnClickCallback cb, OH_UI_ViewHandle *handle)
        : cb_(cb), handle_(handle) {}
    ~CapiDialogCancelListener() override = default;

    bool OnClick(OHOS::UIView &view, const OHOS::ClickEvent &event) override
    {
        if (cb_) {
            cb_(handle_);
        }
        return true;
    }

private:
    OH_UI_OnClickCallback cb_;
    OH_UI_ViewHandle *handle_;
};

class DialogState final : public OHOS::UiCapi::ViewState {
public:
    std::string title;
    std::string text;
    std::unique_ptr<CapiDialogButtonListener> buttons[3];
    std::unique_ptr<CapiDialogCancelListener> cancel;
};

bool IsDialog(const OH_UI_ViewHandle *handle)
{
    return handle != nullptr && !handle->deleting && handle->kind == OH_UI_KIND_DIALOG &&
           handle->view != nullptr && handle->dialogState != nullptr;
}

/* RootView key listener: bridges RootView::OnKeyActListener to the C callback.
   RootView::SetOnKeyActListener BORROWS the pointer and does NOT delete it on
   Clear/replace, so we keep a single process-lifetime adapter and just swap
   the snapshotted callback. This avoids leaking a new adapter on every Set
   and avoids use-after-free on Clear (the root never owns/deletes it). */
class CapiRootKeyEventListener : public OHOS::RootView::OnKeyActListener {
public:
    CapiRootKeyEventListener() = default;
    ~CapiRootKeyEventListener() = default;

    void SetCallback(OH_UI_OnKeyEventListener cb) { cb_ = cb; }
    OH_UI_OnKeyEventListener GetCallback() const { return cb_; }

    bool OnKeyAct(OHOS::UIView &view, const OHOS::KeyEvent &event) override
    {
        if (cb_) {
            /* The native RootView passes itself as &view. Use the live
               focused view from FocusManager when available so the callback
               receives the actual key target, not the root. Fall back to the
               root view when no view has focus. The handle is a stack
               temporary — callers must NOT call OH_UI_View_Delete or
               SetViewId on it (would corrupt memory). */
            OHOS::UIView *target = nullptr;
            OHOS::FocusManager *fm = OHOS::FocusManager::GetInstance();
            if (fm != nullptr) {
                target = fm->GetFocusedView();
            }
            if (target == nullptr) {
                target = &view;
            }
            OH_UI_ViewHandle tmp = {};
            tmp.view = target;
            tmp.ownsView = false;
            tmp.kind = OH_UI_KIND_VIEW;
            tmp.temporary = true;
            cb_(&tmp, event.GetKeyId(), event.GetState());
        }
        return true;
    }

private:
    OH_UI_OnKeyEventListener cb_ = nullptr;
};

CapiRootKeyEventListener &RootKeyListener()
{
    static CapiRootKeyEventListener instance;
    return instance;
}

/* TimePicker selected listener: UITimePicker delivers via OnTimePickerStoped. */
class CapiTimePickerSelectedListener : public OHOS::UITimePicker::SelectedListener {
public:
    void SetCallback(OH_UI_OnSelectedCallback cb) { cb_ = cb; }
    CapiTimePickerSelectedListener(OH_UI_OnSelectedCallback cb, OH_UI_ViewHandle *handle)
        : cb_(cb), handle_(handle) {}
    ~CapiTimePickerSelectedListener() = default;

    void OnTimePickerStoped(OHOS::UITimePicker &picker) override
    {
        if (cb_) {
            const char *hourStr = picker.GetSelectHour();
            int32 hour = 0;
            if (hourStr != nullptr) {
                constexpr int decimalRadix = 10;
                hour = static_cast<int32>(std::strtol(hourStr, nullptr, decimalRadix));
            }
            cb_(handle_, hour);
        }
    }

private:
    OH_UI_OnSelectedCallback cb_;
    OH_UI_ViewHandle *handle_;
};

/* Keep one adapter per widget for its lifetime. Replacing a callback never
 * deletes an adapter that may still be on the native dispatch stack. */
template<typename Native, typename Listener, typename Base>
class WidgetListenerState final : public OHOS::UiCapi::ViewState {
public:
    template<typename Callback>
    WidgetListenerState(Native *view, OH_UI_ViewHandle *handle, Callback cb,
                        void (Native::*setter)(Base *))
        : view_(view), listener_(cb, handle), setter_(setter) {}

    template<typename Callback>
    void Update(Callback cb)
    {
        listener_.SetCallback(cb);
        (view_->*setter_)(cb != nullptr ? &listener_ : nullptr);
    }

    void BeforeDelete() override { (view_->*setter_)(nullptr); }

private:
    Native *view_;
    Listener listener_;
    void (Native::*setter_)(Base *);
};

template<typename Listener, typename Native, typename Base, typename Callback>
OH_UI_ErrCode SetWidgetListener(OH_UI_ViewHandle *handle, Callback cb,
                                void (Native::*setter)(Base *))
{
    using namespace OHOS::UiCapi;
    auto *native = static_cast<Native *>(GetView(handle));
    if (native == nullptr || handle->temporary) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    using State = WidgetListenerState<Native, Listener, Base>;
    auto *state = static_cast<State *>(GetState(handle, StateSlot::WIDGET));
    if (state == nullptr) {
        if (cb == nullptr) {
            (native->*setter)(nullptr);
            return OH_UI_ERR_OK;
        }
        state = new (std::nothrow) State(native, handle, cb, setter);
        if (state == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        if (!SetState(handle, StateSlot::WIDGET, state)) {
            delete state;
            return OH_UI_ERR_INVALID_PARAM;
        }
    }
    state->Update(cb);
    return OH_UI_ERR_OK;
}

/* Stable font-name storage: the native vector font backend borrows the
   ttfName pointer (fontInfo_[i].ttfName = ttfName). The strings here live
   for process lifetime so unregister/re-register never dangles. */
std::unordered_set<std::string> &FontNameRegistry()
{
    static std::unordered_set<std::string> registry;
    return registry;
}

/* Sentinel returned by UIFont::RegisterFontInfo / UnregisterFontInfo on
   failure. Matches UIFontVector::FONT_INVALID_TTF_ID (0xFF) without pulling
   the freetype-headed ui_font_vector.h into the capi build target. */
constexpr uint8_t FONT_INVALID_TTF_ID = 0xFF;

const char *StableFontName(const char *ttfName)
{
    if (ttfName == nullptr) {
        return nullptr;
    }
    auto &reg = FontNameRegistry();
    auto result = reg.emplace(ttfName);
    return result.first->c_str();
}

/* Map OH_UI_StyleKey -> native style enum value. Explicit mapping (not a
   cast) so future enum drift is caught at compile time and the public
   values stay stable even if the native enum is reordered. */
bool MapStyleKey(OH_UI_StyleKey key, uint8_t &outNative)
{
    switch (key) {
        case OH_UI_STYLE_BACKGROUND_COLOR: outNative = OHOS::STYLE_BACKGROUND_COLOR; return true;
        case OH_UI_STYLE_BACKGROUND_OPA:   outNative = OHOS::STYLE_BACKGROUND_OPA;   return true;
        case OH_UI_STYLE_BORDER_RADIUS:    outNative = OHOS::STYLE_BORDER_RADIUS;    return true;
        case OH_UI_STYLE_BORDER_COLOR:     outNative = OHOS::STYLE_BORDER_COLOR;     return true;
        case OH_UI_STYLE_BORDER_OPA:       outNative = OHOS::STYLE_BORDER_OPA;       return true;
        case OH_UI_STYLE_BORDER_WIDTH:     outNative = OHOS::STYLE_BORDER_WIDTH;     return true;
        case OH_UI_STYLE_PADDING_LEFT:     outNative = OHOS::STYLE_PADDING_LEFT;     return true;
        case OH_UI_STYLE_PADDING_RIGHT:    outNative = OHOS::STYLE_PADDING_RIGHT;    return true;
        case OH_UI_STYLE_PADDING_TOP:      outNative = OHOS::STYLE_PADDING_TOP;      return true;
        case OH_UI_STYLE_PADDING_BOTTOM:   outNative = OHOS::STYLE_PADDING_BOTTOM;   return true;
        case OH_UI_STYLE_TEXT_COLOR:       outNative = OHOS::STYLE_TEXT_COLOR;       return true;
        case OH_UI_STYLE_TEXT_FONT:        outNative = OHOS::STYLE_TEXT_FONT;        return true;
        case OH_UI_STYLE_LINE_SPACE:       outNative = OHOS::STYLE_LINE_SPACE;       return true;
        case OH_UI_STYLE_LETTER_SPACE:     outNative = OHOS::STYLE_LETTER_SPACE;     return true;
        case OH_UI_STYLE_LINE_HEIGHT:      outNative = OHOS::STYLE_LINE_HEIGHT;      return true;
        case OH_UI_STYLE_LINE_COLOR:       outNative = OHOS::STYLE_LINE_COLOR;       return true;
        case OH_UI_STYLE_LINE_WIDTH:       outNative = OHOS::STYLE_LINE_WIDTH;       return true;
        case OH_UI_STYLE_LINE_OPA:         outNative = OHOS::STYLE_LINE_OPA;         return true;
        case OH_UI_STYLE_LINE_CAP:         outNative = OHOS::STYLE_LINE_CAP;         return true;
        default: return false;
    }
}

/* Safe classification: returns the native UIViewType only when the handle
   actually wraps a UIView (kind == VIEW). Returns UI_NUMBER_MAX for dialog
   or invalid handles so callers can reject wrong-type without invoking a
   virtual on a non-UIView (UIDialog is HeapBase-derived). */
OHOS::UIViewType SafeGetViewType(const OH_UI_ViewHandle *h)
{
    if (OHOS::UiCapi::GetView(h) == nullptr) {
        return OHOS::UI_NUMBER_MAX;
    }
    return h->view->GetViewType();
}

/* True if the handle wraps a progress widget (box or circle). Both inherit
   UIAbstractProgress; used to guard generic OH_UI_Progress_* setters so a
   wrong-type handle is rejected before the static_cast to UIAbstractProgress. */
bool IsProgressHandle(const OH_UI_ViewHandle *h)
{
    OHOS::UIViewType t = SafeGetViewType(h);
    return t == OHOS::UI_BOX_PROGRESS || t == OHOS::UI_CIRCLE_PROGRESS;
}

/* ===== Helper: enum mapping functions ===== */

uint8_t ToInternalLineBreakMode(OH_UI_LineBreakMode mode)
{
    switch (mode) {
        case OH_UI_LINE_BREAK_MODE_CLIP:
            return OHOS::UILabel::LINE_BREAK_CLIP;
        case OH_UI_LINE_BREAK_MODE_ELLIPSIS:
            return OHOS::UILabel::LINE_BREAK_ELLIPSIS;
        case OH_UI_LINE_BREAK_MODE_WRAP:
            return OHOS::UILabel::LINE_BREAK_WRAP;
        case OH_UI_LINE_BREAK_MODE_BREAK:
            return OHOS::UILabel::LINE_BREAK_WRAP;
        case OH_UI_LINE_BREAK_MODE_ADAPT:
            return OHOS::UILabel::LINE_BREAK_ADAPT;
        case OH_UI_LINE_BREAK_MODE_STRETCH:
            return OHOS::UILabel::LINE_BREAK_STRETCH;
        case OH_UI_LINE_BREAK_MODE_MARQUEE:
            return OHOS::UILabel::LINE_BREAK_MARQUEE;
        default:
            return OHOS::UILabel::LINE_BREAK_WRAP;
    }
}

OHOS::UITextLanguageAlignment ToInternalTextAlign(OH_UI_TextAlign align)
{
    switch (align) {
        case OH_UI_TEXT_ALIGN_LEFT:
            return OHOS::TEXT_ALIGNMENT_LEFT;
        case OH_UI_TEXT_ALIGN_CENTER:
            return OHOS::TEXT_ALIGNMENT_CENTER;
        case OH_UI_TEXT_ALIGN_RIGHT:
            return OHOS::TEXT_ALIGNMENT_RIGHT;
        case OH_UI_TEXT_ALIGN_TOP:
            return OHOS::TEXT_ALIGNMENT_TOP;
        case OH_UI_TEXT_ALIGN_BOTTOM:
            return OHOS::TEXT_ALIGNMENT_BOTTOM;
        default:
            return OHOS::TEXT_ALIGNMENT_LEFT;
    }
}

OHOS::UITextLanguageDirect ToInternalTextDirect(OH_UI_TextDirect direct)
{
    switch (direct) {
        case OH_UI_TEXT_DIRECT_LTR:
            return OHOS::TEXT_DIRECT_LTR;
        case OH_UI_TEXT_DIRECT_RTL:
            return OHOS::TEXT_DIRECT_RTL;
        case OH_UI_TEXT_DIRECT_MIXED:
            return OHOS::TEXT_DIRECT_MIXED;
        default:
            return OHOS::TEXT_DIRECT_LTR;
    }
}

OHOS::UIImageView::ImageResizeMode ToInternalResizeMode(OH_UI_ImageResizeMode mode)
{
    /* Native UIImageView::ImageResizeMode order: NONE=0, COVER=1, CONTAIN=2,
       FILL=3, CENTER=4, SCALE_DOWN=5. The public D enum keeps 0..3 stable
       (6.0) and appends NONE/FILL/SCALE_DOWN at 4..6 (7.0); map explicitly so
       the appended values are never confused with the 6.0 ones. STRETCH(3)
       maps to native FILL (unchanged 6.0 behavior). */
    switch (mode) {
        case OH_UI_IMAGE_RESIZE_MODE_CONTAIN:
            return OHOS::UIImageView::ImageResizeMode::CONTAIN;
        case OH_UI_IMAGE_RESIZE_MODE_COVER:
            return OHOS::UIImageView::ImageResizeMode::COVER;
        case OH_UI_IMAGE_RESIZE_MODE_CENTER:
            return OHOS::UIImageView::ImageResizeMode::CENTER;
        case OH_UI_IMAGE_RESIZE_MODE_STRETCH:
            return OHOS::UIImageView::ImageResizeMode::FILL;
        case OH_UI_IMAGE_RESIZE_MODE_NONE:
            return OHOS::UIImageView::ImageResizeMode::NONE;
        case OH_UI_IMAGE_RESIZE_MODE_FILL:
            return OHOS::UIImageView::ImageResizeMode::FILL;
        case OH_UI_IMAGE_RESIZE_MODE_SCALE_DOWN:
            return OHOS::UIImageView::ImageResizeMode::SCALE_DOWN;
        default:
            return OHOS::UIImageView::ImageResizeMode::CONTAIN;
    }
}

OHOS::EasingFunc ToInternalEasingFunc(OH_UI_EasingCurve curve)
{
    // Public easing enum values are contiguous from LINEAR=0 through CIRC=30.
    static_assert(OH_UI_EASING_CURVE_LINEAR == 0 && OH_UI_EASING_CURVE_EASE_IN_OUT_CIRC == 30,
        "Easing enum ordinals changed; update the mapping table");
    static const OHOS::EasingFunc EASING_FUNCTIONS[] = {
        OHOS::EasingEquation::LinearEaseNone,
        OHOS::EasingEquation::CubicEaseIn,
        OHOS::EasingEquation::CubicEaseOut,
        OHOS::EasingEquation::CubicEaseInOut,
        OHOS::EasingEquation::QuadEaseIn,
        OHOS::EasingEquation::QuadEaseOut,
        OHOS::EasingEquation::QuadEaseInOut,
        OHOS::EasingEquation::CubicEaseIn,
        OHOS::EasingEquation::CubicEaseOut,
        OHOS::EasingEquation::CubicEaseInOut,
        OHOS::EasingEquation::QuintEaseIn,
        OHOS::EasingEquation::QuintEaseOut,
        OHOS::EasingEquation::QuintEaseInOut,
        OHOS::EasingEquation::QuintEaseIn,
        OHOS::EasingEquation::QuintEaseOut,
        OHOS::EasingEquation::QuintEaseInOut,
        OHOS::EasingEquation::SineEaseIn,
        OHOS::EasingEquation::SineEaseOut,
        OHOS::EasingEquation::SineEaseInOut,
        OHOS::EasingEquation::CubicEaseIn,
        OHOS::EasingEquation::CubicEaseOut,
        OHOS::EasingEquation::CubicEaseInOut,
        OHOS::EasingEquation::CubicEaseIn,
        OHOS::EasingEquation::CubicEaseOut,
        OHOS::EasingEquation::CubicEaseInOut,
        OHOS::EasingEquation::BackEaseIn,
        OHOS::EasingEquation::BackEaseOut,
        OHOS::EasingEquation::BackEaseInOut,
        OHOS::EasingEquation::CircEaseIn,
        OHOS::EasingEquation::CircEaseOut,
        OHOS::EasingEquation::CircEaseInOut
    };
    const int index = static_cast<int>(curve);
    if (index < 0 || index >= static_cast<int>(sizeof(EASING_FUNCTIONS) / sizeof(EASING_FUNCTIONS[0]))) {
        return OHOS::EasingEquation::LinearEaseNone;
    }
    return EASING_FUNCTIONS[index];
}

OHOS::Paint::PaintStyle ToInternalPaintStyle(OH_UI_PaintStyle style)
{
    switch (style) {
        case OH_UI_PAINT_STYLE_FILL:
            return OHOS::Paint::PaintStyle::FILL_STYLE;
        case OH_UI_PAINT_STYLE_STROKE:
            return OHOS::Paint::PaintStyle::STROKE_STYLE;
        case OH_UI_PAINT_STYLE_FILL_STROKE:
            return OHOS::Paint::PaintStyle::STROKE_FILL_STYLE;
        default:
            return OHOS::Paint::PaintStyle::FILL_STYLE;
    }
}

OHOS::InputType ToInternalInputType(OH_UI_InputType type)
{
    switch (type) {
        case OH_UI_INPUT_TYPE_NORMAL:
            return OHOS::InputType::TEXT_TYPE;
        case OH_UI_INPUT_TYPE_PASSWORD:
            return OHOS::InputType::PASSWORD_TYPE;
        case OH_UI_INPUT_TYPE_NUMBER:
        default:
            return OHOS::InputType::TEXT_TYPE;
    }
}

OHOS::UIDialog::DialogButtonType ToInternalDialogButtonType(OH_UI_DialogButtonType type)
{
    switch (type) {
        case OH_UI_DIALOG_BUTTON_POSITIVE:
            return OHOS::UIDialog::DialogButtonType::BUTTON_LEFT;
        case OH_UI_DIALOG_BUTTON_NEGATIVE:
            return OHOS::UIDialog::DialogButtonType::BUTTON_RIGHT;
        case OH_UI_DIALOG_BUTTON_NEUTRAL:
            return OHOS::UIDialog::DialogButtonType::BUTTON_MID;
        default:
            return OHOS::UIDialog::DialogButtonType::BUTTON_LEFT;
    }
}

OHOS::UISwipeView::AlignMode ToInternalSwipeAlignMode(OH_UI_SwipeAlignMode mode)
{
    switch (mode) {
        case OH_UI_SWIPE_ALIGN_START:
            return OHOS::UISwipeView::AlignMode::ALIGN_LEFT;
        case OH_UI_SWIPE_ALIGN_CENTER:
            return OHOS::UISwipeView::AlignMode::ALIGN_CENTER;
        case OH_UI_SWIPE_ALIGN_END:
            return OHOS::UISwipeView::AlignMode::ALIGN_RIGHT;
        default:
            return OHOS::UISwipeView::AlignMode::ALIGN_CENTER;
    }
}

} // anonymous namespace

/* ===== View base operations ===== */

#ifdef __cplusplus
namespace {
template<typename T, OHOS::UIViewType Type>
T *TypedView(OH_UI_ViewHandle *handle)
{
    return SafeGetViewType(handle) == Type ? static_cast<T *>(OHOS::UiCapi::GetView(handle)) : nullptr;
}

using Label = OHOS::UILabel;
using ArcLabel = OHOS::UIArcLabel;
using ImageView = OHOS::UIImageView;

class CapiText final : public OHOS::Text {
public:
    OHOS::Point MeasureInBox(const OHOS::Rect &rect, const OHOS::Style &style, uint16_t &lines, uint16_t &ellipsis)
    {
        const auto oldSize = textSize_;
        const bool oldExpandWidth = expandWidth_;
        expandWidth_ = false;
        textSize_ = {0, 0};
        ReMeasureTextSize(rect, style);
        const auto size = textSize_;
        ellipsis = GetEllipsisIndex(rect, style);
        uint32_t maxLineBytes = 0;
        lines = GetLine(rect.GetWidth(), style.letterSpace_, TEXT_ELLIPSIS_END_INV, maxLineBytes);
        textSize_ = oldSize;
        expandWidth_ = oldExpandWidth;
        return size;
    }
};

class CapiLabel final : public Label {
public:
    CapiText &GetTextLayout()
    {
        InitLabelText();
        return *static_cast<CapiText *>(labelText_);
    }

    void SetBaseline(bool enabled)
    {
        SetSupportBaseLine(enabled);
        RefreshLabel();
    }

protected:
    void InitLabelText() override
    {
        if (labelText_ == nullptr) {
            labelText_ = new CapiText();
        }
    }
};

using RepeatButton = OHOS::UIRepeatButton;
using LabelButton = OHOS::UILabelButton;
using ExtendImageView = OHOS::UIExtendImageView;
using Axis = OHOS::UIAxis;

class CapiImage final : public ImageView {
public:
    void GetImageHeader(OHOS::ImageHeader &header) const
    {
        image_.GetHeader(header);
    }
};

class CapiExtendImage final : public ExtendImageView {
public:
    CapiExtendImage() : next_(head_)
    {
        head_ = this;
        SetCanvas(nullptr);
    }

    ~CapiExtendImage() override
    {
        CapiExtendImage **slot = &head_;
        while (*slot != this) {
            slot = &(*slot)->next_;
        }
        *slot = next_;
    }

    void BindCanvas(OHOS::UIView *canvas)
    {
        SetCanvas(canvas);
        boundCanvas_ = canvas;
    }

    static void UnbindCanvas(OHOS::UIView *canvas)
    {
        for (auto *image = head_; image != nullptr; image = image->next_) {
            if (image->boundCanvas_ == canvas) {
                image->BindCanvas(nullptr);
            }
        }
    }

    void GetImageHeader(OHOS::ImageHeader &header) const
    {
        image_.GetHeader(header);
    }

private:
    CapiExtendImage *next_ = nullptr;
    OHOS::UIView *boundCanvas_ = nullptr;
    static CapiExtendImage *head_;
};

CapiExtendImage *CapiExtendImage::head_ = nullptr;

template<typename T>
OH_UI_ViewHandle *CreateAdaptedView(CapiViewType type)
{
    auto *handle = OHOS::UiCapi::AdoptView(new (std::nothrow) T());
    if (handle != nullptr) {
        handle->capiViewType = type;
    }
    return handle;
}

template<typename T>
T *GetAdaptedView(OH_UI_ViewHandle *handle, CapiViewType type)
{
    return handle != nullptr && handle->capiViewType == type ?
        static_cast<T *>(OHOS::UiCapi::GetView(handle)) : nullptr;
}

class ImagePixels final : public OHOS::UiCapi::ViewState {
public:
    std::unique_ptr<uint8_t[]> pixels;
};

OH_UI_ErrCode TranslateImageHeader(const OHOS::ImageHeader &native, OH_UI_ImageHeader &header)
{
    if (native.width == 0 || native.height == 0) {
        return OH_UI_ERR_UNKNOWN;
    }
    if (native.colorMode > OHOS::ARGB4444) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    header = {native.width, native.height, static_cast<OH_UI_PixelFormat>(native.colorMode)};
    return OH_UI_ERR_OK;
}

uint32_t BitmapPixelBytes(OH_UI_PixelFormat format)
{
    constexpr uint32_t rgb888Bytes = 3;
    constexpr uint32_t packed16BitBytes = sizeof(uint16_t);
    switch (format) {
        case OH_UI_PIXEL_ARGB8888:
        case OH_UI_PIXEL_XRGB8888:
            return sizeof(uint32_t);
        case OH_UI_PIXEL_RGB888:
            return rgb888Bytes;
        case OH_UI_PIXEL_RGB565:
        case OH_UI_PIXEL_ARGB1555:
        case OH_UI_PIXEL_ARGB4444:
            return packed16BitBytes;
        default:
            return 0;
    }
}
} // namespace

extern "C" {
#endif

OH_UI_ViewHandle *OH_UI_View_Create(void)
{
    OHOS::UIView *view = new (std::nothrow) OHOS::UIView();
    if (view == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete view;
        return nullptr;
    }
    handle->view = view;
    handle->ownsView = true;
    return handle;
}

static void DeleteNativeView(OH_UI_ViewHandle *view)
{
    if (view->ownsView && view->kind == OH_UI_KIND_VIEW && view->view != nullptr) {
        CapiExtendImage::UnbindCanvas(view->view);
        if (view->view->IsViewGroup()) {
            /* Children remain owned by their handles. Clear parent pointers
             * before freeing the container so either deletion order is safe. */
            static_cast<OHOS::UIViewGroup *>(view->view)->RemoveAll();
        }
    }
    if (view->ownsView && view->view != nullptr) {
        if (view->kind == OH_UI_KIND_DIALOG) {
            delete reinterpret_cast<OHOS::UIDialog *>(view->view);
        } else {
            OHOS::UIView *parent = view->view->GetParent();
            if (parent != nullptr) {
                static_cast<OHOS::UIViewGroup *>(parent)->Remove(view->view);
            }
            delete view->view;
        }
        view->view = nullptr;
    }
}

static void DeleteOwnedViewStrings(OH_UI_ViewHandle *view)
{
    /* The native view may borrow these buffers; destroy it before freeing them. */
    if (view->viewId != nullptr) {
        if (view->view != nullptr && !view->ownsView && view->kind != OH_UI_KIND_DIALOG) {
            view->view->SetViewId(nullptr);
        }
        delete[] view->viewId;
        view->viewId = nullptr;
    }
    if (view->ownedPickerItems != nullptr) {
        for (uint32_t i = 0; i < view->ownedPickerItemCount; i++) {
            delete[] view->ownedPickerItems[i];
        }
        delete[] view->ownedPickerItems;
        view->ownedPickerItems = nullptr;
        view->ownedPickerItemCount = 0;
    }
    if (view->ownedSiblingIds != nullptr) {
        for (uint32_t i = 0; i < view->ownedSiblingIdCount; i++) {
            delete[] view->ownedSiblingIds[i];
        }
        delete[] view->ownedSiblingIds;
        view->ownedSiblingIds = nullptr;
        view->ownedSiblingIdCount = 0;
    }
}

OH_UI_ErrCode OH_UI_View_Delete(OH_UI_ViewHandle *view)
{
    if (view == nullptr || view->deleting || view->temporary) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->deleting = true;
    for (auto *state : view->states) {
        if (state != nullptr) {
            state->BeforeDelete();
        }
    }
    DeleteNativeView(view);
    DeleteOwnedViewStrings(view);
    for (auto *state : view->states) {
        delete state;
    }
    delete view->dialogState;
    delete view;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetPosition(OH_UI_ViewHandle *view, int32 x, int32 y)
{
    if (OHOS::UiCapi::GetView(view) == nullptr || x < std::numeric_limits<int16_t>::min() ||
        x > std::numeric_limits<int16_t>::max() || y < std::numeric_limits<int16_t>::min() ||
        y > std::numeric_limits<int16_t>::max()) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->view->SetPosition(static_cast<int16_t>(x), static_cast<int16_t>(y));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetSize(OH_UI_ViewHandle *view, int32 width, int32 height)
{
    if (OHOS::UiCapi::GetView(view) == nullptr || width < 0 || width > std::numeric_limits<int16_t>::max() ||
        height < 0 || height > std::numeric_limits<int16_t>::max()) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->view->SetWidth(static_cast<int16_t>(width));
    view->view->SetHeight(static_cast<int16_t>(height));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetVisible(OH_UI_ViewHandle *view, boolean visible)
{
    if (OHOS::UiCapi::GetView(view) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->view->SetVisible(visible);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_AddChild(OH_UI_ViewHandle *parent, OH_UI_ViewHandle *child)
{
    OHOS::UIView *parentView = OHOS::UiCapi::GetView(parent);
    OHOS::UIView *childView = OHOS::UiCapi::GetView(child);
    if (parentView == nullptr || childView == nullptr || !parentView->IsViewGroup() ||
        childView->GetParent() != nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    for (OHOS::UIView *ancestor = parentView; ancestor != nullptr; ancestor = ancestor->GetParent()) {
        if (ancestor == childView) {
            return OH_UI_ERR_INVALID_PARAM;
        }
    }
    static_cast<OHOS::UIViewGroup *>(parentView)->Add(childView);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_RemoveChild(OH_UI_ViewHandle *parent, OH_UI_ViewHandle *child)
{
    OHOS::UIView *parentView = OHOS::UiCapi::GetView(parent);
    OHOS::UIView *childView = OHOS::UiCapi::GetView(child);
    if (parentView == nullptr || childView == nullptr || !parentView->IsViewGroup() ||
        childView->GetParent() != parentView) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIViewGroup *>(parentView)->Remove(childView);
    return OH_UI_ERR_OK;
}

/* OH_UI_View_SetOnClick is implemented in oh_ui_core_ext.cpp so it shares the
 * EventListenerState composite and the touchable_ invariant with the other
 * SetOn* listeners. */

OH_UI_ErrCode OH_UI_View_SetBackgroundColor(OH_UI_ViewHandle *view, uint32 color)
{
    if (OHOS::UiCapi::GetView(view) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->view->SetStyle(OHOS::STYLE_BACKGROUND_COLOR, static_cast<int64_t>(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetPadding(OH_UI_ViewHandle *view, int32 left, int32 top, int32 right, int32 bottom)
{
    if (OHOS::UiCapi::GetView(view) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->view->SetStyle(OHOS::STYLE_PADDING_LEFT, static_cast<int64_t>(left));
    view->view->SetStyle(OHOS::STYLE_PADDING_TOP, static_cast<int64_t>(top));
    view->view->SetStyle(OHOS::STYLE_PADDING_RIGHT, static_cast<int64_t>(right));
    view->view->SetStyle(OHOS::STYLE_PADDING_BOTTOM, static_cast<int64_t>(bottom));
    return OH_UI_ERR_OK;
}

/* ===== Root view operations ===== */

OH_UI_ViewHandle *OH_UI_RootView_GetInstance(void)
{
    OHOS::RootView *root = OHOS::RootView::GetInstance();
    if (root == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        return nullptr;
    }
    handle->view = root;
    handle->ownsView = false;
    return handle;
}

OH_UI_ErrCode OH_UI_RootView_Invalidate(void)
{
    OHOS::RootView *root = OHOS::RootView::GetInstance();
    if (root == nullptr) {
        return OH_UI_ERR_INIT;
    }
    root->Invalidate();
    return OH_UI_ERR_OK;
}

/* ===== Label operations ===== */

OH_UI_ViewHandle *OH_UI_Label_Create(void)
{
    return CreateAdaptedView<CapiLabel>(CapiViewType::LABEL);
}

OH_UI_ErrCode OH_UI_Label_SetText(OH_UI_ViewHandle *label, const char *text)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UILabel *>(label->view)->SetText(text);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetTextColor(OH_UI_ViewHandle *label, uint32 color)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL) { return OH_UI_ERR_INVALID_PARAM; }
    if (label == nullptr || label->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UILabel *>(label->view)->SetTextColor(UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetFont(OH_UI_ViewHandle *label, const char *fontName, int32 fontSize)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL) { return OH_UI_ERR_INVALID_PARAM; }
    if (label == nullptr || label->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UILabel *>(label->view)->SetFont(fontName, static_cast<uint8_t>(fontSize));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetFontSize(OH_UI_ViewHandle *label, int32 fontSize)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL) { return OH_UI_ERR_INVALID_PARAM; }
    if (label == nullptr || label->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UILabel *>(label->view)->SetFont(nullptr, static_cast<uint8_t>(fontSize));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetAlign(OH_UI_ViewHandle *label, OH_UI_TextAlign align)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL) { return OH_UI_ERR_INVALID_PARAM; }
    if (label == nullptr || label->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Map the unified OH_UI_TextAlign to the internal horizontal alignment */
    OHOS::UITextLanguageAlignment hAlign = ToInternalTextAlign(align);
    static_cast<OHOS::UILabel *>(label->view)->SetAlign(hAlign);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetLineBreakMode(OH_UI_ViewHandle *label, OH_UI_LineBreakMode mode)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL) { return OH_UI_ERR_INVALID_PARAM; }
    if (label == nullptr || label->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UILabel *>(label->view)->SetLineBreakMode(ToInternalLineBreakMode(mode));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_GetText(OH_UI_ViewHandle *label, char *text, uint32 size)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL) { return OH_UI_ERR_INVALID_PARAM; }
    if (label == nullptr || label->view == nullptr || text == nullptr || size == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    const char *src = static_cast<OHOS::UILabel *>(label->view)->GetText();
    if (src == nullptr) {
        text[0] = '\0';
        return OH_UI_ERR_OK;
    }
    size_t copyLength = std::min(std::strlen(src), static_cast<size_t>(size - 1));
    if (copyLength != 0 && memcpy_s(text, size, src, copyLength) != EOK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    text[copyLength] = '\0';
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_GetTextWidth(OH_UI_ViewHandle *label, int32 *width)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL) { return OH_UI_ERR_INVALID_PARAM; }
    if (label == nullptr || label->view == nullptr || width == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *width = static_cast<int32>(static_cast<OHOS::UILabel *>(label->view)->GetTextWidth());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_GetTextHeight(OH_UI_ViewHandle *label, int32 *height)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL) { return OH_UI_ERR_INVALID_PARAM; }
    if (label == nullptr || label->view == nullptr || height == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *height = static_cast<int32>(static_cast<OHOS::UILabel *>(label->view)->GetTextHeight());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetVerticalAlign(OH_UI_ViewHandle *label, OH_UI_TextAlign align)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL) { return OH_UI_ERR_INVALID_PARAM; }
    if (label == nullptr || label->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Get current horizontal alignment and set both */
    OHOS::UITextLanguageAlignment hAlign = static_cast<OHOS::UILabel *>(label->view)->GetHorAlign();
    OHOS::UITextLanguageAlignment vAlign = ToInternalTextAlign(align);
    static_cast<OHOS::UILabel *>(label->view)->SetAlign(hAlign, vAlign);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetDirect(OH_UI_ViewHandle *handle, OH_UI_TextDirect direct)
{
    auto *label = TypedView<Label, OHOS::UI_LABEL>(handle);
    if (label == nullptr || (direct != OH_UI_TEXT_DIRECT_LTR && direct != OH_UI_TEXT_DIRECT_RTL &&
                             direct != OH_UI_TEXT_DIRECT_MIXED)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    label->SetDirect(ToInternalTextDirect(direct));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetRollSpeed(OH_UI_ViewHandle *label, uint16 speed)
{
    if (SafeGetViewType(label) != OHOS::UI_LABEL) { return OH_UI_ERR_INVALID_PARAM; }
    if (label == nullptr || label->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UILabel *>(label->view)->SetRollSpeed(speed);
    return OH_UI_ERR_OK;
}

/* ===== Button operations ===== */

OH_UI_ViewHandle *OH_UI_Button_Create(void)
{
    OHOS::UILabelButton *button = new (std::nothrow) OHOS::UILabelButton();
    if (button == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete button;
        return nullptr;
    }
    handle->view = button;
    handle->ownsView = true;
    return handle;
}

OH_UI_ErrCode OH_UI_Button_SetText(OH_UI_ViewHandle *button, const char *text)
{
    if (SafeGetViewType(button) != OHOS::UI_LABEL_BUTTON || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UILabelButton *>(button->view)->SetText(text);
    button->view->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Button_Disable(OH_UI_ViewHandle *button)
{
    if (SafeGetViewType(button) != OHOS::UI_LABEL_BUTTON && SafeGetViewType(button) != OHOS::UI_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (button == nullptr || button->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIButton *>(button->view)->Disable();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Button_Enable(OH_UI_ViewHandle *button)
{
    if (SafeGetViewType(button) != OHOS::UI_LABEL_BUTTON && SafeGetViewType(button) != OHOS::UI_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (button == nullptr || button->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIButton *>(button->view)->Enable();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Button_SetImageSrc(OH_UI_ViewHandle *button, const char *defaultPath, const char *triggeredPath)
{
    if (SafeGetViewType(button) != OHOS::UI_LABEL_BUTTON && SafeGetViewType(button) != OHOS::UI_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (button == nullptr || button->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIButton *>(button->view)->SetImageSrc(defaultPath, triggeredPath);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetExpand(OH_UI_ViewHandle *handle, boolean expandWidth, boolean expandHeight)
{
    auto *label = TypedView<Label, OHOS::UI_LABEL>(handle);
    if (label == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (expandWidth) {
        label->SetLineBreakMode(expandHeight ? Label::LINE_BREAK_ADAPT : Label::LINE_BREAK_STRETCH);
    } else {
        label->SetLineBreakMode(expandHeight ? Label::LINE_BREAK_WRAP : Label::LINE_BREAK_CLIP);
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_MeasureText(OH_UI_ViewHandle *handle, int16 width, int16 height, OH_UI_TextLayout *layout)
{
    auto *label = GetAdaptedView<CapiLabel>(handle, CapiViewType::LABEL);
    if (label == nullptr || width <= 0 || height <= 0 || layout == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint16_t ellipsis;
    const OHOS::Rect bounds(0, 0, width - 1, height - 1);
    const auto size = label->GetTextLayout().MeasureInBox(bounds, label->GetStyleConst(), layout->lineCount, ellipsis);
    layout->width = size.x;
    layout->height = size.y;
    layout->ellipsisOffset = ellipsis == OHOS::Text::TEXT_ELLIPSIS_END_INV ? UINT32_MAX : ellipsis;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_GetLetterIndex(OH_UI_ViewHandle *handle, int16 x, uint16 *index)
{
    auto *label = GetAdaptedView<CapiLabel>(handle, CapiViewType::LABEL);
    if (label == nullptr || index == nullptr || x < 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto &text = label->GetTextLayout();
    if (text.GetDirect() != OHOS::TEXT_DIRECT_LTR) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    *index = text.GetLetterIndexByLinePosition(label->GetStyleConst(), label->GetContentRect().GetWidth(), x, 0);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_GetPositionByLetterIndex(OH_UI_ViewHandle *handle, uint16 start, uint16 count, uint16 *x)
{
    auto *label = GetAdaptedView<CapiLabel>(handle, CapiViewType::LABEL);
    if (label == nullptr || x == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    const char *value = label->GetText();
    size_t length = 0;
    for (; value != nullptr && *value != 0; ++value) {
        if ((static_cast<uint8_t>(*value) & 0xc0u) != 0x80u) {
            ++length;
        }
    }
    if (static_cast<uint32_t>(start) + count > length) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *x = label->GetTextLayout().GetPosXByLetterIndex(label->GetContentRect(), label->GetStyleConst(), start, count);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Font_GetId(const char *name, uint8 size, uint16 *fontId)
{
    if (name == nullptr || *name == 0 || size == 0 || fontId == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto *font = OHOS::UIFont::GetInstance();
    const auto id = font->GetFontId(name, size);
    OHOS::FontHeader header {};
    if (font->GetFontHeader(header, id, size) != 0) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    *fontId = id;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetFontSizeScale(OH_UI_ViewHandle *handle, float ratio)
{
    auto *label = TypedView<Label, OHOS::UI_LABEL>(handle);
    if (label == nullptr || !std::isfinite(ratio) || ratio <= 0.0f) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#if defined(CONFIG_SCALE_FONT_SIZE) && (CONFIG_SCALE_FONT_SIZE == 1)
    return label->SetFontSizeScale(ratio) ? OH_UI_ERR_OK : OH_UI_ERR_INVALID_PARAM;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ViewHandle *OH_UI_ArcLabel_Create(void)
{
    auto *label = new (std::nothrow) ArcLabel();
    if (label == nullptr) {
        return nullptr;
    }
    return OHOS::UiCapi::AdoptView(label);
}

OH_UI_ErrCode OH_UI_Label_SetFontId(OH_UI_ViewHandle *handle, uint16 fontId)
{
    auto *view = TypedView<Label, OHOS::UI_LABEL>(handle);
    if (view == nullptr || fontId >= OHOS::UIFontBuilder::GetInstance()->GetTotalFontId()) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetFontId(fontId);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_GetFontId(OH_UI_ViewHandle *handle, uint16 *fontId)
{
    auto *view = GetAdaptedView<CapiLabel>(handle, CapiViewType::LABEL);
    if (view == nullptr || fontId == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *fontId = view->GetTextLayout().GetFontId();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetSupportBaseline(OH_UI_ViewHandle *handle, boolean enabled)
{
    auto *view = GetAdaptedView<CapiLabel>(handle, CapiViewType::LABEL);
    if (view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetBaseline(enabled);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetEliminateTrailingSpaces(OH_UI_ViewHandle *handle, boolean enabled)
{
    auto *view = TypedView<Label, OHOS::UI_LABEL>(handle);
    if (view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetEliminateTrailingSpaces(enabled);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_GetMetaTextWidth(OH_UI_ViewHandle *handle, int16 *width)
{
    auto *view = GetAdaptedView<CapiLabel>(handle, CapiViewType::LABEL);
    if (view == nullptr || width == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *width = view->GetTextLayout().GetMetaTextWidth(view->GetStyleConst());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_SetText(OH_UI_ViewHandle *handle, const char *text)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetText(text);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_SetFont(OH_UI_ViewHandle *handle, const char *name, uint8 size)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr || name == nullptr || size == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetFont(name, size);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_SetFontId(OH_UI_ViewHandle *handle, uint16 fontId)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr || fontId >= OHOS::UIFontBuilder::GetInstance()->GetTotalFontId()) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetFontId(fontId);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_SetCenter(OH_UI_ViewHandle *handle, int16 x, int16 y)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetArcTextCenter(x, y);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_SetRadius(OH_UI_ViewHandle *handle, uint16 radius)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr || radius == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetArcTextRadius(radius);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_SetAngle(OH_UI_ViewHandle *handle, int16 start, int16 end)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetArcTextAngle(start, end);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_SetOrientation(OH_UI_ViewHandle *handle, OH_UI_ArcTextOrientation orientation)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr || (orientation != OH_UI_ARC_TEXT_INSIDE && orientation != OH_UI_ARC_TEXT_OUTSIDE)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetArcTextOrientation(static_cast<OHOS::TextOrientation>(orientation));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_Start(OH_UI_ViewHandle *handle)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->Start();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_Stop(OH_UI_ViewHandle *handle)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->Stop();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_SetRollSpeed(OH_UI_ViewHandle *handle, uint16 speed)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr || speed == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetRollSpeed(speed);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ArcLabel_SetRollCount(OH_UI_ViewHandle *handle, uint16 count)
{
    auto *view = TypedView<ArcLabel, OHOS::UI_ARC_LABEL>(handle);
    if (view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetRollCount(count);
    return OH_UI_ERR_OK;
}

/* ===== Image operations ===== */

OH_UI_ViewHandle *OH_UI_Image_Create(void)
{
    return CreateAdaptedView<CapiImage>(CapiViewType::IMAGE);
}

OH_UI_ErrCode OH_UI_Image_SetSource(OH_UI_ViewHandle *handle, const char *path)
{
    auto *image = TypedView<ImageView, OHOS::UI_IMAGE_VIEW>(handle);
    if (image == nullptr || path == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    image->SetSrc(path);
    auto *state = static_cast<ImagePixels *>(OHOS::UiCapi::GetState(handle, OHOS::UiCapi::StateSlot::IMAGE));
    const auto *current = image->GetImageInfo();
    if (state != nullptr && (image->GetSrcType() != OHOS::IMG_SRC_VARIABLE ||
                             current == nullptr || current->data != state->pixels.get())) {
        state->pixels.reset();
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Image_SetBitmap(OH_UI_ViewHandle *handle, const OH_UI_ImageHeader *header,
                                    const uint8 *pixels, uint32 size)
{
    auto *image = TypedView<ImageView, OHOS::UI_IMAGE_VIEW>(handle);
    if (image == nullptr || header == nullptr || pixels == nullptr || header->width == 0 || header->height == 0 ||
        header->width > INT16_MAX || header->height > INT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    const auto bytes = BitmapPixelBytes(header->format);
    const uint64_t required = static_cast<uint64_t>(header->width) * header->height * bytes;
    if (bytes == 0 || size == 0 || required != size) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    // A throwing make_unique would change the C API's NO_MEMORY return contract.
    auto copy = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[size]);
    if (!copy) {
        return OH_UI_ERR_NO_MEMORY;
    }
    if (memcpy_s(copy.get(), size, pixels, size) != EOK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    constexpr auto slot = OHOS::UiCapi::StateSlot::IMAGE;
    auto *state = static_cast<ImagePixels *>(OHOS::UiCapi::GetState(handle, slot));
    if (state == nullptr) {
        state = new (std::nothrow) ImagePixels();
        if (state == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        if (!OHOS::UiCapi::SetState(handle, slot, state)) {
            delete state;
            return OH_UI_ERR_INVALID_PARAM;
        }
    }
    OHOS::ImageInfo info {};
    info.header.width = header->width;
    info.header.height = header->height;
    info.header.colorMode = static_cast<uint8_t>(header->format);
    info.dataSize = size;
    info.data = copy.get();
    image->SetSrc(&info);
    const auto *updated = image->GetImageInfo();
    if (updated == nullptr || updated->data != copy.get()) {
        return OH_UI_ERR_NO_MEMORY;
    }
    state->pixels.swap(copy);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Image_GetHeader(OH_UI_ViewHandle *handle, OH_UI_ImageHeader *header)
{
    if (header == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::ImageHeader native {};
    auto *image = GetAdaptedView<CapiImage>(handle, CapiViewType::IMAGE);
    if (image != nullptr) {
        image->GetImageHeader(native);
    } else {
        auto *extended = GetAdaptedView<CapiExtendImage>(handle, CapiViewType::EXTEND_IMAGE);
        if (extended == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        extended->GetImageHeader(native);
    }
    return TranslateImageHeader(native, *header);
}

OH_UI_ErrCode OH_UI_Image_GetSourceType(OH_UI_ViewHandle *handle, OH_UI_ImageSourceType *type)
{
    auto *image = TypedView<ImageView, OHOS::UI_IMAGE_VIEW>(handle);
    if (image == nullptr || type == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    switch (image->GetSrcType()) {
        case OHOS::IMG_SRC_FILE: *type = OH_UI_IMAGE_SOURCE_FILE; break;
        case OHOS::IMG_SRC_VARIABLE: *type = OH_UI_IMAGE_SOURCE_BITMAP; break;
        default: *type = OH_UI_IMAGE_SOURCE_UNKNOWN; break;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Image_PreParse(const char *path, OH_UI_ImageHeader *header)
{
    if (path == nullptr || *path == 0 || header == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Image image;
    if (!image.SetSrc(path)) {
        return OH_UI_ERR_UNKNOWN;
    }
    OHOS::ImageHeader native {};
    image.GetHeader(native);
    return TranslateImageHeader(native, *header);
}

OH_UI_ErrCode OH_UI_Image_SetEdgeSmoothRadius(OH_UI_ViewHandle *handle, uint16 radius)
{
    auto *image = TypedView<ImageView, OHOS::UI_IMAGE_VIEW>(handle);
    if (image == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#if ENABLE_PNG && !CACHE_JPEG_AND_PNG && defined(GRAPHIC_ENABLE_BLUR_EFFECT_FLAG) && GRAPHIC_ENABLE_BLUR_EFFECT_FLAG
    image->SetEdgeSmoothRadius(radius);
    return OH_UI_ERR_OK;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Image_SetResizeMode(OH_UI_ViewHandle *image, OH_UI_ImageResizeMode mode)
{
    if (SafeGetViewType(image) != OHOS::UI_IMAGE_VIEW) { return OH_UI_ERR_INVALID_PARAM; }
    if (image == nullptr || image->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIImageView *>(image->view)->SetResizeMode(ToInternalResizeMode(mode));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Image_SetAutoEnable(OH_UI_ViewHandle *image, boolean autoEnable)
{
    if (SafeGetViewType(image) != OHOS::UI_IMAGE_VIEW) { return OH_UI_ERR_INVALID_PARAM; }
    if (image == nullptr || image->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIImageView *>(image->view)->SetAutoEnable(autoEnable);
    return OH_UI_ERR_OK;
}

/* ===== TextureMapper operations ===== */

OH_UI_ViewHandle *OH_UI_TextureMapper_Create(void)
{
    OHOS::UITextureMapper *mapper = new (std::nothrow) OHOS::UITextureMapper();
    if (mapper == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete mapper;
        return nullptr;
    }
    handle->view = mapper;
    handle->ownsView = true;
    return handle;
}

OH_UI_ErrCode OH_UI_TextureMapper_SetScale(OH_UI_ViewHandle *mapper, float scaleX, float scaleY)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->SetScaleEnd(scaleX);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_SetScaleStart(OH_UI_ViewHandle *mapper, float scaleX, float scaleY)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->SetScaleStart(scaleX);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_SetRotate(OH_UI_ViewHandle *mapper, float angle)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->SetRotateEnd(static_cast<int16_t>(angle));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_SetRotateStart(OH_UI_ViewHandle *mapper, float angle)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->SetRotateStart(static_cast<int16_t>(angle));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_SetDurationTime(OH_UI_ViewHandle *mapper, uint32 durationMs)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->SetDurationTime(static_cast<uint16_t>(durationMs));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_SetDelayTime(OH_UI_ViewHandle *mapper, uint32 delayMs)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->SetDelayTime(static_cast<uint16_t>(delayMs));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_SetPivot(OH_UI_ViewHandle *mapper, float pivotX, float pivotY)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->SetPivot(pivotX, pivotY);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_SetEasingCurve(OH_UI_ViewHandle *mapper, OH_UI_EasingCurve curve)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->SetEasingFunc(ToInternalEasingFunc(curve));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_Start(OH_UI_ViewHandle *mapper)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->Start();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_Cancel(OH_UI_ViewHandle *mapper)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->Cancel();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_Reset(OH_UI_ViewHandle *mapper)
{
    if (SafeGetViewType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITextureMapper *>(mapper->view)->Reset();
    return OH_UI_ERR_OK;
}

/* ===== FlexLayout operations ===== */

OH_UI_ViewHandle *OH_UI_FlexLayout_Create(void)
{
    OHOS::FlexLayout *layout = new (std::nothrow) OHOS::FlexLayout();
    if (layout == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete layout;
        return nullptr;
    }
    handle->view = layout;
    handle->ownsView = true;
    handle->capiViewType = CapiViewType::FLEX;
    return handle;
}

OH_UI_ErrCode OH_UI_FlexLayout_SetDirection(OH_UI_ViewHandle *layout, OH_UI_FlexDirection direction)
{
    if (GetAdaptedView<OHOS::FlexLayout>(layout, CapiViewType::FLEX) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::DirectionType dir = OHOS::LAYOUT_HOR;
    switch (direction) {
        case OH_UI_FLEX_DIRECTION_ROW:
            dir = OHOS::LAYOUT_HOR;
            break;
        case OH_UI_FLEX_DIRECTION_COLUMN:
            dir = OHOS::LAYOUT_VER;
            break;
        case OH_UI_FLEX_DIRECTION_ROW_REVERSE:
            dir = OHOS::LAYOUT_HOR_R;
            break;
        case OH_UI_FLEX_DIRECTION_COLUMN_REVERSE:
            dir = OHOS::LAYOUT_VER_R;
            break;
    }
    static_cast<OHOS::FlexLayout *>(layout->view)->SetLayoutDirection(dir);
    layout->flexDirection = dir;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_FlexLayout_SetAlign(OH_UI_ViewHandle *layout, OH_UI_Align align)
{
    auto *native = GetAdaptedView<OHOS::FlexLayout>(layout, CapiViewType::FLEX);
    if (native == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (align < OH_UI_ALIGN_TOP_START || align > OH_UI_ALIGN_BOTTOM_END) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    const OHOS::AlignType positions[] = { OHOS::ALIGN_START, OHOS::ALIGN_CENTER, OHOS::ALIGN_END };
    OHOS::AlignType horizontal = positions[static_cast<unsigned>(align) % 3];
    OHOS::AlignType vertical = positions[static_cast<unsigned>(align) / 3];
    bool row = layout->flexDirection == OHOS::LAYOUT_HOR || layout->flexDirection == OHOS::LAYOUT_HOR_R;
    native->SetMajorAxisAlign(row ? horizontal : vertical);
    native->SetSecondaryAxisAlign(row ? vertical : horizontal);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_FlexLayout_SetMajorAxisAlign(OH_UI_ViewHandle *layout, OH_UI_FlexAlign align)
{
    if (GetAdaptedView<OHOS::FlexLayout>(layout, CapiViewType::FLEX) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::AlignType a = OHOS::ALIGN_START;
    switch (align) {
        case OH_UI_FLEX_ALIGN_START: a = OHOS::ALIGN_START; break;
        case OH_UI_FLEX_ALIGN_CENTER: a = OHOS::ALIGN_CENTER; break;
        case OH_UI_FLEX_ALIGN_END: a = OHOS::ALIGN_END; break;
        case OH_UI_FLEX_ALIGN_SPACE_BETWEEN: a = OHOS::ALIGN_BETWEEN; break;
        case OH_UI_FLEX_ALIGN_SPACE_AROUND: a = OHOS::ALIGN_AROUND; break;
        case OH_UI_FLEX_ALIGN_SPACE_EVENLY: a = OHOS::ALIGN_EVENLY; break;
    }
    static_cast<OHOS::FlexLayout *>(layout->view)->SetMajorAxisAlign(a);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_FlexLayout_SetSecondaryAxisAlign(OH_UI_ViewHandle *layout, OH_UI_FlexAlign align)
{
    if (GetAdaptedView<OHOS::FlexLayout>(layout, CapiViewType::FLEX) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::AlignType a = OHOS::ALIGN_START;
    switch (align) {
        case OH_UI_FLEX_ALIGN_START: a = OHOS::ALIGN_START; break;
        case OH_UI_FLEX_ALIGN_CENTER: a = OHOS::ALIGN_CENTER; break;
        case OH_UI_FLEX_ALIGN_END: a = OHOS::ALIGN_END; break;
        case OH_UI_FLEX_ALIGN_SPACE_BETWEEN: a = OHOS::ALIGN_BETWEEN; break;
        case OH_UI_FLEX_ALIGN_SPACE_AROUND: a = OHOS::ALIGN_AROUND; break;
        case OH_UI_FLEX_ALIGN_SPACE_EVENLY: a = OHOS::ALIGN_EVENLY; break;
    }
    static_cast<OHOS::FlexLayout *>(layout->view)->SetSecondaryAxisAlign(a);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_FlexLayout_SetFlexWrap(OH_UI_ViewHandle *layout, OH_UI_FlexWrap wrap)
{
    if (GetAdaptedView<OHOS::FlexLayout>(layout, CapiViewType::FLEX) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t w = OHOS::FlexLayout::NOWRAP;
    switch (wrap) {
        case OH_UI_FLEX_WRAP_NO_WRAP: w = OHOS::FlexLayout::NOWRAP; break;
        case OH_UI_FLEX_WRAP_WRAP: w = OHOS::FlexLayout::WRAP; break;
        case OH_UI_FLEX_WRAP_WRAP_REVERSE: w = OHOS::FlexLayout::WRAP; break;
    }
    static_cast<OHOS::FlexLayout *>(layout->view)->SetFlexWrap(w);
    return OH_UI_ERR_OK;
}

/* ===== GridLayout operations ===== */

OH_UI_ViewHandle *OH_UI_GridLayout_Create(void)
{
    OHOS::GridLayout *layout = new (std::nothrow) OHOS::GridLayout();
    if (layout == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete layout;
        return nullptr;
    }
    handle->view = layout;
    handle->ownsView = true;
    handle->capiViewType = CapiViewType::GRID;
    return handle;
}

OH_UI_ErrCode OH_UI_GridLayout_SetRows(OH_UI_ViewHandle *layout, int32 rows)
{
    if (GetAdaptedView<OHOS::GridLayout>(layout, CapiViewType::GRID) == nullptr || rows <= 0 || rows > UINT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::GridLayout *>(layout->view)->SetRows(static_cast<uint16_t>(rows));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_GridLayout_SetCols(OH_UI_ViewHandle *layout, int32 cols)
{
    if (GetAdaptedView<OHOS::GridLayout>(layout, CapiViewType::GRID) == nullptr || cols <= 0 || cols > UINT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::GridLayout *>(layout->view)->SetCols(static_cast<uint16_t>(cols));
    return OH_UI_ERR_OK;
}

/* ===== Canvas operations ===== */

OH_UI_ViewHandle *OH_UI_Canvas_Create(void)
{
    OHOS::UICanvas *canvas = new (std::nothrow) OHOS::UICanvas();
    if (canvas == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete canvas;
        return nullptr;
    }
    handle->view = canvas;
    handle->ownsView = true;
    return handle;
}

/* ===== Paint operations ===== */

OH_UI_Paint *OH_UI_Paint_Create(void)
{
    return new (std::nothrow) OH_UI_Paint();
}

OH_UI_ErrCode OH_UI_Paint_Delete(OH_UI_Paint *paint)
{
    if (paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    delete paint;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Paint_SetColor(OH_UI_Paint *paint, uint32 color)
{
    if (paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    paint->paint.SetStrokeColor(UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Paint_SetFillColor(OH_UI_Paint *paint, uint32 color)
{
    if (paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    paint->paint.SetFillColor(UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Paint_SetStrokeWidth(OH_UI_Paint *paint, float width)
{
    if (paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    paint->paint.SetStrokeWidth(static_cast<uint16_t>(width));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Paint_SetStyle(OH_UI_Paint *paint, OH_UI_PaintStyle style)
{
    if (paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    paint->paint.SetStyle(ToInternalPaintStyle(style));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Paint_SetCapStyle(OH_UI_Paint *paint, OH_UI_CapStyle cap)
{
    if (paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#if defined(GRAPHIC_ENABLE_LINECAP_FLAG) && GRAPHIC_ENABLE_LINECAP_FLAG
    OHOS::LineCap internalCap;
    switch (cap) {
        case OH_UI_CAP_STYLE_BUTT:
            internalCap = OHOS::BUTT_CAP;
            break;
        case OH_UI_CAP_STYLE_ROUND:
            internalCap = OHOS::ROUND_CAP;
            break;
        case OH_UI_CAP_STYLE_SQUARE:
            internalCap = OHOS::SQUARE_CAP;
            break;
        default:
            return OH_UI_ERR_INVALID_PARAM;
    }
    paint->paint.SetLineCap(internalCap);
    return OH_UI_ERR_OK;
#else
    (void)cap;
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Paint_SetLineJoin(OH_UI_Paint *paint, OH_UI_LineJoin lineJoin)
{
    if (paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#if defined(GRAPHIC_ENABLE_LINEJOIN_FLAG) && GRAPHIC_ENABLE_LINEJOIN_FLAG
    OHOS::LineJoin internalJoin;
    switch (lineJoin) {
        case OH_UI_LINE_JOIN_MITER:
            internalJoin = OHOS::MITER_JOIN;
            break;
        case OH_UI_LINE_JOIN_ROUND:
            internalJoin = OHOS::ROUND_JOIN;
            break;
        case OH_UI_LINE_JOIN_BEVEL:
            internalJoin = OHOS::BEVEL_JOIN;
            break;
        default:
            return OH_UI_ERR_INVALID_PARAM;
    }
    paint->paint.SetLineJoin(internalJoin);
    return OH_UI_ERR_OK;
#else
    (void)lineJoin;
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Paint_SetOpacity(OH_UI_Paint *paint, uint8 opacity)
{
    if (paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    paint->paint.SetOpacity(opacity);
    return OH_UI_ERR_OK;
}

/* ===== Canvas draw operations ===== */

OH_UI_ErrCode OH_UI_Canvas_DrawLine(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint,
    int32 x1, int32 y1, int32 x2, int32 y2)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point start { static_cast<int16_t>(x1), static_cast<int16_t>(y1) };
    OHOS::Point end { static_cast<int16_t>(x2), static_cast<int16_t>(y2) };
    static_cast<OHOS::UICanvas *>(canvas->view)->DrawLine(start, end, paint->paint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_DrawRect(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint,
    int32 x, int32 y, int32 width, int32 height)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point start { static_cast<int16_t>(x), static_cast<int16_t>(y) };
    static_cast<OHOS::UICanvas *>(canvas->view)->DrawRect(
        start, static_cast<int16_t>(height), static_cast<int16_t>(width), paint->paint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_DrawCircle(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint,
    int32 cx, int32 cy, int32 radius)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point center { static_cast<int16_t>(cx), static_cast<int16_t>(cy) };
    static_cast<OHOS::UICanvas *>(canvas->view)->DrawCircle(
        center, static_cast<uint16_t>(radius), paint->paint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_DrawArc(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint,
    int32 cx, int32 cy, int32 radius, float startAngle, float endAngle)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point center { static_cast<int16_t>(cx), static_cast<int16_t>(cy) };
    static_cast<OHOS::UICanvas *>(canvas->view)->DrawArc(
        center, static_cast<uint16_t>(radius),
        static_cast<int16_t>(startAngle), static_cast<int16_t>(endAngle), paint->paint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_DrawSector(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint,
    int32 cx, int32 cy, int32 radius, float startAngle, float endAngle)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point center { static_cast<int16_t>(cx), static_cast<int16_t>(cy) };
    static_cast<OHOS::UICanvas *>(canvas->view)->DrawSector(
        center, static_cast<uint16_t>(radius),
        static_cast<int16_t>(startAngle), static_cast<int16_t>(endAngle), paint->paint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_DrawCurve(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint,
    int32 x1, int32 y1, int32 x2, int32 y2, int32 x3, int32 y3, int32 x4, int32 y4)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point ctrl1 { static_cast<int16_t>(x2), static_cast<int16_t>(y2) };
    OHOS::Point ctrl2 { static_cast<int16_t>(x3), static_cast<int16_t>(y3) };
    OHOS::Point endPt { static_cast<int16_t>(x4), static_cast<int16_t>(y4) };
    static_cast<OHOS::UICanvas *>(canvas->view)->DrawCurve(ctrl1, ctrl2, endPt, paint->paint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_DrawLabel(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint,
    const char *text, int32 x, int32 y)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point start { static_cast<int16_t>(x), static_cast<int16_t>(y) };
    OHOS::UICanvas::FontStyle fontStyle;
    static_cast<OHOS::UICanvas *>(canvas->view)->DrawLabel(
        start, text, 0, fontStyle, paint->paint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_DrawLabelWithWidth(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint,
    const char *text, int32 x, int32 y, int32 maxWidth)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point start { static_cast<int16_t>(x), static_cast<int16_t>(y) };
    OHOS::UICanvas::FontStyle fontStyle;
    static_cast<OHOS::UICanvas *>(canvas->view)->DrawLabel(
        start, text, static_cast<uint16_t>(maxWidth), fontStyle, paint->paint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_DrawImage(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint,
    const char *path, int32 x, int32 y)
{
    (void)canvas;
    (void)paint;
    (void)path;
    (void)x;
    (void)y;
    return OH_UI_ERR_NOT_SUPPORTED;
}

/* ===== Canvas path operations ===== */

OH_UI_ErrCode OH_UI_Canvas_BeginPath(OH_UI_ViewHandle *canvas)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UICanvas *>(canvas->view)->BeginPath();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_MoveTo(OH_UI_ViewHandle *canvas, int32 x, int32 y)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point pt { static_cast<int16_t>(x), static_cast<int16_t>(y) };
    static_cast<OHOS::UICanvas *>(canvas->view)->MoveTo(pt);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_LineTo(OH_UI_ViewHandle *canvas, int32 x, int32 y)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point pt { static_cast<int16_t>(x), static_cast<int16_t>(y) };
    static_cast<OHOS::UICanvas *>(canvas->view)->LineTo(pt);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_ArcTo(OH_UI_ViewHandle *canvas, int32 x1, int32 y1,
    int32 x2, int32 y2, float radius)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point center { static_cast<int16_t>(x1), static_cast<int16_t>(y1) };
    constexpr int16_t fullCircleDegrees = 360;
    static_cast<OHOS::UICanvas *>(canvas->view)->ArcTo(
        center, static_cast<uint16_t>(radius),
        static_cast<int16_t>(0), fullCircleDegrees);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_ClosePath(OH_UI_ViewHandle *canvas)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UICanvas *>(canvas->view)->ClosePath();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_DrawPath(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UICanvas *>(canvas->view)->DrawPath(paint->paint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_Clear(OH_UI_ViewHandle *canvas)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UICanvas *>(canvas->view)->Clear();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_FillPath(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    paint->paint.SetStyle(OHOS::Paint::PaintStyle::FILL_STYLE);
    static_cast<OHOS::UICanvas *>(canvas->view)->DrawPath(paint->paint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_Save(OH_UI_ViewHandle *canvas)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Paint dummyPaint;
    static_cast<OHOS::UICanvas *>(canvas->view)->Save(dummyPaint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_Restore(OH_UI_ViewHandle *canvas)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UICanvas *>(canvas->view)->Restore();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Canvas_MeasureText(OH_UI_ViewHandle *canvas, OH_UI_Paint *paint,
    const char *text, float *width)
{
    if (SafeGetViewType(canvas) != OHOS::UI_CANVAS || paint == nullptr || text == nullptr || width == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UICanvas::FontStyle fontStyle;
    OHOS::Point result = static_cast<OHOS::UICanvas *>(canvas->view)->MeasureText(text, fontStyle);
    *width = static_cast<float>(result.x);
    return OH_UI_ERR_OK;
}

/* ===== Animator operations ===== */

OH_UI_Animator *OH_UI_Animator_Create(void)
{
    OH_UI_Animator *anim = new (std::nothrow) OH_UI_Animator();
    if (anim == nullptr) {
        return nullptr;
    }
    anim->animator = new (std::nothrow) OHOS::Animator();
    if (anim->animator == nullptr) {
        delete anim;
        return nullptr;
    }
    anim->callback = nullptr;
    anim->boundView = nullptr;
    anim->stopCallback = nullptr;
    anim->ownsAnimator = true;
    return anim;
}

OH_UI_ErrCode OH_UI_Animator_Delete(OH_UI_Animator *animator)
{
    if (animator == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (animator->ownsAnimator && animator->animator != nullptr) {
        animator->animator->Stop();
        delete animator->animator;
    }
    if (animator->callback != nullptr) {
        delete animator->callback;
    }
    delete animator;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_SetTarget(OH_UI_Animator *animator, OH_UI_ViewHandle *view)
{
    if (animator == nullptr || animator->animator == nullptr || view == nullptr || view->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    animator->boundView = view->view;
    bool repeat = false;
    uint32_t time = 0;
    if (animator->animator != nullptr) {
        repeat = animator->animator->IsRepeat();
        time = animator->animator->GetTime();
        delete animator->animator;
    }
    animator->animator = new (std::nothrow) OHOS::Animator(
        animator->callback, view->view, time, repeat);
    if (animator->animator == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_Start(OH_UI_Animator *animator)
{
    if (animator == nullptr || animator->animator == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    animator->animator->Start();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_Stop(OH_UI_Animator *animator)
{
    if (animator == nullptr || animator->animator == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    animator->animator->Stop();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_Pause(OH_UI_Animator *animator)
{
    if (animator == nullptr || animator->animator == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    animator->animator->Pause();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_Resume(OH_UI_Animator *animator)
{
    if (animator == nullptr || animator->animator == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    animator->animator->Resume();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_SetDuration(OH_UI_Animator *animator, uint32 durationMs)
{
    if (animator == nullptr || animator->animator == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    animator->animator->SetTime(durationMs);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_SetRepeat(OH_UI_Animator *animator, boolean repeat)
{
    if (animator == nullptr || animator->animator == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    animator->animator->SetRepeat(repeat);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_SetEasingCurve(OH_UI_Animator *animator, OH_UI_EasingCurve curve)
{
    if (animator == nullptr || animator->animator == nullptr || curve < OH_UI_EASING_CURVE_LINEAR ||
        curve > OH_UI_EASING_CURVE_EASE_IN_OUT_CIRC) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    // The generic animator reports elapsed time and does not interpolate a property.
    return OH_UI_ERR_NOT_SUPPORTED;
}

OH_UI_ErrCode OH_UI_Animator_GetState(OH_UI_Animator *animator, OH_UI_AnimationState *state)
{
    if (animator == nullptr || animator->animator == nullptr || state == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t s = animator->animator->GetState();
    switch (s) {
        case OHOS::Animator::STOP:
            *state = OH_UI_ANIMATION_STATE_STOPPED;
            break;
        case OHOS::Animator::START:
        case OHOS::Animator::RUNNING:
            *state = OH_UI_ANIMATION_STATE_RUNNING;
            break;
        case OHOS::Animator::PAUSE:
            *state = OH_UI_ANIMATION_STATE_PAUSED;
            break;
        default:
            *state = OH_UI_ANIMATION_STATE_IDLE;
            break;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_GetTime(OH_UI_Animator *animator, uint32 *timeMs)
{
    if (animator == nullptr || animator->animator == nullptr || timeMs == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *timeMs = animator->animator->GetTime();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_SetStopCallback(OH_UI_Animator *animator, OH_UI_AnimatorStopCallback callback)
{
    if (animator == nullptr || animator->animator == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    animator->stopCallback = callback;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Animator_SetFrameCallback(OH_UI_Animator *animator, OH_UI_AnimatorFrameCallback callback)
{
    if (animator == nullptr || animator->animator == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (animator->callback != nullptr) {
        delete animator->callback;
        animator->callback = nullptr;
    }
    if (callback == nullptr) {
        bool repeat = animator->animator->IsRepeat();
        uint32_t time = animator->animator->GetTime();
        delete animator->animator;
        animator->animator = new (std::nothrow) OHOS::Animator(
            nullptr, animator->boundView, time, repeat);
        if (animator->animator == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        return OH_UI_ERR_OK;
    }
    auto *cb = new (std::nothrow) CapiAnimatorFrameCallback(callback, animator);
    if (cb == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    animator->callback = cb;
    bool repeat = animator->animator->IsRepeat();
    uint32_t time = animator->animator->GetTime();
    delete animator->animator;
    animator->animator = new (std::nothrow) OHOS::Animator(
        cb, animator->boundView, time, repeat);
    if (animator->animator == nullptr) {
        delete cb;
        animator->callback = nullptr;
        return OH_UI_ERR_NO_MEMORY;
    }
    return OH_UI_ERR_OK;
}

/* ===== Picker operations ===== */

OH_UI_ViewHandle *OH_UI_Picker_Create(void)
{
    OHOS::UIPicker *picker = new (std::nothrow) OHOS::UIPicker();
    if (picker == nullptr) {
        return nullptr;
    }
    /* Default non-zero item height so the wheel is non-blank even before the
       app calls SetItemHeight. Native default itemsHeight_ is 0 -> blank. */
    picker->SetItemHeight(DEFAULT_PICKER_ITEM_HEIGHT);
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete picker;
        return nullptr;
    }
    handle->view = picker;
    handle->ownsView = true;
    return handle;
}

static OH_UI_ErrCode CopyPickerItems(const char *items[], uint32 count, char **owned, uint32_t &allocatedCount)
{
    for (uint32_t i = 0; i < count; i++) {
        if (items[i] == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        size_t len = std::strlen(items[i]);
        owned[i] = new (std::nothrow) char[len + 1];
        if (owned[i] == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        if (len != 0 && memcpy_s(owned[i], len + 1, items[i], len) != EOK) {
            delete[] owned[i];
            return OH_UI_ERR_INVALID_PARAM;
        }
        owned[i][len] = '\0';
        allocatedCount++;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetItems(OH_UI_ViewHandle *picker, const char *items[], uint32 count)
{
    if (picker == nullptr || picker->view == nullptr || items == nullptr ||
        SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (count == 0 || count > UINT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Deep-copy the caller's array + strings. Native UIPicker::SetValues
       BORROWS the array (rangeValue_ = value) and Refresh re-reads it on
       every SetItemHeight/layout pass. Without an owned copy, a later
       SetItemHeight after the caller freed/overwrote the buffer would read
       freed memory. The wrapper owns the copy for the picker's lifetime. */
    /* Value-init () so all slots are nullptr; on early failure we only free
       slots [0..allocatedCount) without reading uninitialized memory. */
    char **owned = new (std::nothrow) char *[count]();
    if (owned == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    uint32_t allocatedCount = 0;
    OH_UI_ErrCode err = CopyPickerItems(items, count, owned, allocatedCount);
    if (err != OH_UI_ERR_OK) {
        for (uint32_t i = 0; i < allocatedCount; i++) {
            delete[] owned[i];
        }
        delete[] owned;
        return err;
    }
    /* Call native SetValues. CRITICAL: native UIPicker::SetValues stores
       rangeValue_ = value BEFORE calling Refresh, so even if Refresh fails
       (returns false) the picker STILL references our new array. Freeing it
       would cause UAF on a later SetItemHeight/Refresh. Therefore we ALWAYS
       transfer ownership of the new array to the handle and free the OLD
       array (which the picker no longer references after SetValues stored
       the new pointer), regardless of success or failure. */
    static_cast<OHOS::UIPicker *>(picker->view)->SetValues(
        const_cast<const char **>(owned), static_cast<uint16_t>(count));
    /* Free the OLD owned array (picker no longer references it). */
    if (picker->ownedPickerItems != nullptr) {
        for (uint32_t i = 0; i < picker->ownedPickerItemCount; i++) {
            delete[] picker->ownedPickerItems[i];
        }
        delete[] picker->ownedPickerItems;
    }
    picker->ownedPickerItems = owned;
    picker->ownedPickerItemCount = count;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetRange(OH_UI_ViewHandle *picker, int32 start, int32 end)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetValues(
        static_cast<int16_t>(start), static_cast<int16_t>(end));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetSelected(OH_UI_ViewHandle *picker, int32 index)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetSelected(static_cast<uint16_t>(index));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_GetSelected(OH_UI_ViewHandle *picker, int32 *index)
{
    if (picker == nullptr || picker->view == nullptr || index == nullptr ||
        SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *index = static_cast<int32>(static_cast<OHOS::UIPicker *>(picker->view)->GetSelected());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetTextColor(OH_UI_ViewHandle *picker, uint32 color)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetTextColor(
        UintToColorType(0), UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetBackgroundColor(OH_UI_ViewHandle *picker, uint32 color)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetTextColor(
        UintToColorType(color), UintToColorType(0));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetHighlightFont(OH_UI_ViewHandle *picker, const char *fontName, int32 fontSize)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetHighlightFont(fontName, static_cast<uint8_t>(fontSize));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetBackgroundFont(OH_UI_ViewHandle *picker, const char *fontName, int32 fontSize)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetBackgroundFont(fontName, static_cast<uint8_t>(fontSize));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetOnSelectedListener(OH_UI_ViewHandle *picker, OH_UI_OnSelectedCallback callback)
{
    if (SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return SetWidgetListener<CapiPickerSelectedListener>(picker, callback, &OHOS::UIPicker::RegisterSelectedListener);
}

OH_UI_ErrCode OH_UI_Picker_SetLoopState(OH_UI_ViewHandle *picker, boolean loop)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetLoopState(loop);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetItemHeight(OH_UI_ViewHandle *picker, int32 height)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Reject non-positive AND out-of-int16-range: native SetItemHeight takes
       int16_t, so 65536 would silently truncate to 0 and look like a no-op.
       Validate 1..INT16_MAX before the cast. */
    if (height <= 0 || height > INT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetItemHeight(static_cast<int16_t>(height));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetDragACCLevel(OH_UI_ViewHandle *picker, uint16 level)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetDragACCLevel(level);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetSwipeACCLevel(OH_UI_ViewHandle *picker, uint16 level)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetSwipeACCLevel(level);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetReboundSize(OH_UI_ViewHandle *picker, uint16 size)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetReboundSize(size);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetAutoAlignTime(OH_UI_ViewHandle *picker, uint16 timeMs)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetAutoAlignTime(timeMs);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_SetScrollBlankSize(OH_UI_ViewHandle *picker, uint16 size)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->SetScrollBlankSize(size);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Picker_ClearValues(OH_UI_ViewHandle *picker)
{
    if (picker == nullptr || picker->view == nullptr || SafeGetViewType(picker) != OHOS::UI_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIPicker *>(picker->view)->ClearValues();
    return OH_UI_ERR_OK;
}

/* ===== Slider operations ===== */

OH_UI_ViewHandle *OH_UI_Slider_Create(void)
{
    OHOS::UISlider *slider = new (std::nothrow) OHOS::UISlider();
    if (slider == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete slider;
        return nullptr;
    }
    handle->view = slider;
    handle->ownsView = true;
    return handle;
}

OH_UI_ErrCode OH_UI_Slider_SetRange(OH_UI_ViewHandle *slider, int32 min, int32 max)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) { return OH_UI_ERR_INVALID_PARAM; }
    if (slider == nullptr || slider->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISlider *>(slider->view)->SetRange(
        static_cast<int16_t>(max), static_cast<int16_t>(min));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_SetValue(OH_UI_ViewHandle *slider, int32 value)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) { return OH_UI_ERR_INVALID_PARAM; }
    if (slider == nullptr || slider->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISlider *>(slider->view)->SetValue(static_cast<int16_t>(value));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_GetValue(OH_UI_ViewHandle *slider, int32 *value)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) { return OH_UI_ERR_INVALID_PARAM; }
    if (slider == nullptr || slider->view == nullptr || value == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *value = static_cast<int32>(static_cast<OHOS::UISlider *>(slider->view)->GetValue());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_SetKnobColor(OH_UI_ViewHandle *slider, uint32 color)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) { return OH_UI_ERR_INVALID_PARAM; }
    if (slider == nullptr || slider->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISlider *>(slider->view)->SetKnobColor(UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_SetSliderColor(OH_UI_ViewHandle *slider, uint32 color)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) { return OH_UI_ERR_INVALID_PARAM; }
    if (slider == nullptr || slider->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISlider *>(slider->view)->SetSliderColor(
        UintToColorType(0), UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_SetOnChangeListener(OH_UI_ViewHandle *slider, OH_UI_OnSliderCallback callback)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto *listener = SliderListener(slider, callback != nullptr);
    if (listener == nullptr) {
        return callback == nullptr ? OH_UI_ERR_OK : OH_UI_ERR_NO_MEMORY;
    }
    listener->SetChange(callback);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_SetKnobWidth(OH_UI_ViewHandle *slider, int32 width)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) { return OH_UI_ERR_INVALID_PARAM; }
    if (slider == nullptr || slider->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISlider *>(slider->view)->SetKnobWidth(static_cast<int16_t>(width));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_SetKnobRadius(OH_UI_ViewHandle *slider, int32 radius)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) { return OH_UI_ERR_INVALID_PARAM; }
    if (slider == nullptr || slider->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISlider *>(slider->view)->SetKnobRadius(static_cast<int16_t>(radius));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_SetKnobImage(OH_UI_ViewHandle *slider, const char *path)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) { return OH_UI_ERR_INVALID_PARAM; }
    if (slider == nullptr || slider->view == nullptr || path == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISlider *>(slider->view)->SetKnobImage(path);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_SetSliderImage(OH_UI_ViewHandle *slider, const char *bgPath, const char *fgPath)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) { return OH_UI_ERR_INVALID_PARAM; }
    if (slider == nullptr || slider->view == nullptr || bgPath == nullptr || fgPath == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISlider *>(slider->view)->SetImage(bgPath, fgPath);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_SetOnReleaseCallback(OH_UI_ViewHandle *slider, OH_UI_OnSliderCallback callback)
{
    if (SafeGetViewType(slider) != OHOS::UI_SLIDER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto *listener = SliderListener(slider, callback != nullptr);
    if (listener == nullptr) {
        return callback == nullptr ? OH_UI_ERR_OK : OH_UI_ERR_NO_MEMORY;
    }
    listener->SetRelease(callback);
    return OH_UI_ERR_OK;
}

/* ===== EditText operations ===== */

OH_UI_ViewHandle *OH_UI_EditText_Create(void)
{
    OHOS::UIEditText *edit = new (std::nothrow) OHOS::UIEditText();
    if (edit == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete edit;
        return nullptr;
    }
    handle->view = edit;
    handle->ownsView = true;
    return handle;
}

OH_UI_ErrCode OH_UI_EditText_SetText(OH_UI_ViewHandle *editText, const char *text)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->SetText(text);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_SetHint(OH_UI_ViewHandle *editText, const char *hint)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr || hint == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->SetPlaceholder(hint);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_SetFont(OH_UI_ViewHandle *editText, const char *fontName, int32 fontSize)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->SetFont(fontName, static_cast<uint8_t>(fontSize));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_SetInputType(OH_UI_ViewHandle *editText, OH_UI_InputType inputType)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->SetInputType(ToInternalInputType(inputType));
    /* Record the app-set type so the getter (OH_UI_EditText_GetInputType in
       oh_ui_core_ext.cpp) can return NUMBER distinctly from NORMAL. The native
       framework only models TEXT/PASSWORD, so NUMBER maps to TEXT_TYPE at
       runtime; the wrapper-side record preserves the enumerable distinction. */
    OHOS::UiCapi::RecordEditTextInputType(editText, inputType);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_SetMaxLength(OH_UI_ViewHandle *editText, int32 maxLength)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->SetMaxLength(static_cast<uint16_t>(maxLength));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_SetTextColor(OH_UI_ViewHandle *editText, uint32 color)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->SetTextColor(UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_SetPlaceholderColor(OH_UI_ViewHandle *editText, uint32 color)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->SetPlaceholderColor(UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_GetText(OH_UI_ViewHandle *editText, char *text, uint32 size)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr || text == nullptr || size == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    const char *src = static_cast<OHOS::UIEditText *>(editText->view)->GetText();
    if (src == nullptr) {
        text[0] = '\0';
        return OH_UI_ERR_OK;
    }
    size_t copyLength = std::min(std::strlen(src), static_cast<size_t>(size - 1));
    if (copyLength != 0 && memcpy_s(text, size, src, copyLength) != EOK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    text[copyLength] = '\0';
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_SetOnChangeListener(OH_UI_ViewHandle *editText, OH_UI_OnChangeCallback callback)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return SetWidgetListener<CapiEditTextChangeListener>(editText, callback, &OHOS::UIEditText::SetOnChangeListener);
}

OH_UI_ErrCode OH_UI_EditText_SetCursorColor(OH_UI_ViewHandle *editText, uint32 color)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->SetCursorColor(UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_SetCursorIndex(OH_UI_ViewHandle *editText, uint32 index)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->SetCursorIndex(static_cast<uint16_t>(index));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_GetCursorIndex(OH_UI_ViewHandle *editText, uint32 *index)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr || index == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *index = static_cast<uint32>(static_cast<OHOS::UIEditText *>(editText->view)->GetCursorIndex());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_InsertText(OH_UI_ViewHandle *editText, const char *text)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->InsertText(std::string(text));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_DeleteBackward(OH_UI_ViewHandle *editText, uint32 length)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIEditText *>(editText->view)->DeleteBackward(static_cast<uint32_t>(length));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_GetIsFocus(OH_UI_ViewHandle *editText, boolean *focus)
{
    if (SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) { return OH_UI_ERR_INVALID_PARAM; }
    if (editText == nullptr || editText->view == nullptr || focus == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *focus = static_cast<OHOS::UIEditText *>(editText->view)->GetIsFocus();
    return OH_UI_ERR_OK;
}

/* ===== Dialog operations ===== */

OH_UI_ViewHandle *OH_UI_Dialog_Create(void)
{
#ifdef ENABLE_WINDOW
    OHOS::UIDialog *dialog = new (std::nothrow) OHOS::UIDialog();
    if (dialog == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete dialog;
        return nullptr;
    }
    handle->view = reinterpret_cast<OHOS::UIView *>(dialog);
    handle->ownsView = true;
    handle->kind = OH_UI_KIND_DIALOG;
    handle->dialogState = new (std::nothrow) DialogState();
    if (handle->dialogState == nullptr) {
        delete dialog;
        delete handle;
        return nullptr;
    }
    return handle;
#else
    return nullptr;
#endif
}

OH_UI_ErrCode OH_UI_Dialog_Show(OH_UI_ViewHandle *dialog)
{
    if (!IsDialog(dialog)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#ifdef ENABLE_WINDOW
    auto *native = reinterpret_cast<OHOS::UIDialog *>(dialog->view);
    native->Show();
    // A void native Show can fail to create a window. Do not report that
    // failure as a successful C API operation.
    return native->IsShowing() ? OH_UI_ERR_OK : OH_UI_ERR_UNKNOWN;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Dialog_Dismiss(OH_UI_ViewHandle *dialog)
{
    if (!IsDialog(dialog)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#ifdef ENABLE_WINDOW
    reinterpret_cast<OHOS::UIDialog *>(dialog->view)->Dismiss();
    return OH_UI_ERR_OK;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Dialog_SetTitle(OH_UI_ViewHandle *dialog, const char *title)
{
    if (!IsDialog(dialog) || title == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#ifdef ENABLE_WINDOW
    auto *state = static_cast<DialogState *>(dialog->dialogState);
    state->title = title;
    reinterpret_cast<OHOS::UIDialog *>(dialog->view)->SetTitle(state->title.c_str());
    return OH_UI_ERR_OK;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Dialog_SetText(OH_UI_ViewHandle *dialog, const char *text)
{
    if (!IsDialog(dialog) || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#ifdef ENABLE_WINDOW
    auto *state = static_cast<DialogState *>(dialog->dialogState);
    state->text = text;
    reinterpret_cast<OHOS::UIDialog *>(dialog->view)->SetText(state->text.c_str());
    return OH_UI_ERR_OK;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Dialog_SetContent(OH_UI_ViewHandle *dialog, OH_UI_ViewHandle *content)
{
    (void)dialog;
    (void)content;
    return OH_UI_ERR_NOT_SUPPORTED;
}

OH_UI_ErrCode OH_UI_Dialog_SetButton(OH_UI_ViewHandle *dialog, OH_UI_DialogButtonType buttonType,
    const char *text, OH_UI_DialogButtonCallback callback)
{
    if (!IsDialog(dialog) || text == nullptr || buttonType < OH_UI_DIALOG_BUTTON_POSITIVE ||
        buttonType > OH_UI_DIALOG_BUTTON_NEUTRAL) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#ifdef ENABLE_WINDOW
    auto *state = static_cast<DialogState *>(dialog->dialogState);
    auto &listener = state->buttons[static_cast<unsigned>(buttonType)];
    if (listener == nullptr && callback != nullptr) {
        listener.reset(new (std::nothrow) CapiDialogButtonListener(callback, buttonType, dialog));
        if (listener == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
    }
    if (listener != nullptr) {
        listener->SetCallback(callback);
    }
    reinterpret_cast<OHOS::UIDialog *>(dialog->view)->SetButton(
        ToInternalDialogButtonType(buttonType), text, callback != nullptr ? listener.get() : nullptr);
    return OH_UI_ERR_OK;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Dialog_EnableAutoCancel(OH_UI_ViewHandle *dialog, boolean autoCancel)
{
    if (!IsDialog(dialog)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#ifdef ENABLE_WINDOW
    reinterpret_cast<OHOS::UIDialog *>(dialog->view)->EnableAutoCancel(autoCancel);
    return OH_UI_ERR_OK;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Dialog_SetButtonColor(OH_UI_ViewHandle *dialog, OH_UI_DialogButtonType buttonType, uint32 color)
{
    if (!IsDialog(dialog) || buttonType < OH_UI_DIALOG_BUTTON_POSITIVE ||
        buttonType > OH_UI_DIALOG_BUTTON_NEUTRAL) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#ifdef ENABLE_WINDOW
    reinterpret_cast<OHOS::UIDialog *>(dialog->view)->SetButtonColor(
        ToInternalDialogButtonType(buttonType), UintToColorType(color));
    return OH_UI_ERR_OK;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Dialog_SetOnCancelListener(OH_UI_ViewHandle *dialog, OH_UI_OnClickCallback callback)
{
    if (!IsDialog(dialog)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#ifdef ENABLE_WINDOW
    auto *state = static_cast<DialogState *>(dialog->dialogState);
    if (state->cancel == nullptr && callback != nullptr) {
        state->cancel.reset(new (std::nothrow) CapiDialogCancelListener(callback, dialog));
        if (state->cancel == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
    }
    if (state->cancel != nullptr) {
        state->cancel->SetCallback(callback);
    }
    if (callback != nullptr) {
        reinterpret_cast<OHOS::UIDialog *>(dialog->view)->SetOnCancelListener(state->cancel.get());
    }
    return OH_UI_ERR_OK;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

/* ===== Checkbox operations ===== */

OH_UI_ViewHandle *OH_UI_Checkbox_Create(void)
{
    OHOS::UICheckBox *checkbox = new (std::nothrow) OHOS::UICheckBox();
    if (checkbox == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete checkbox;
        return nullptr;
    }
    handle->view = checkbox;
    handle->ownsView = true;
    return handle;
}

OH_UI_ErrCode OH_UI_Checkbox_SetChecked(OH_UI_ViewHandle *checkbox, boolean checked)
{
    if (SafeGetViewType(checkbox) != OHOS::UI_CHECK_BOX) { return OH_UI_ERR_INVALID_PARAM; }
    if (checkbox == nullptr || checkbox->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UICheckBox *>(checkbox->view)->SetState(
        checked ? OHOS::UICheckBox::SELECTED : OHOS::UICheckBox::UNSELECTED);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Checkbox_IsChecked(OH_UI_ViewHandle *checkbox, boolean *checked)
{
    if (SafeGetViewType(checkbox) != OHOS::UI_CHECK_BOX) { return OH_UI_ERR_INVALID_PARAM; }
    if (checkbox == nullptr || checkbox->view == nullptr || checked == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *checked = (static_cast<OHOS::UICheckBox *>(checkbox->view)->GetState() == OHOS::UICheckBox::SELECTED);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Checkbox_SetImages(OH_UI_ViewHandle *checkbox, const char *checkedPath, const char *uncheckedPath)
{
    if (SafeGetViewType(checkbox) != OHOS::UI_CHECK_BOX) { return OH_UI_ERR_INVALID_PARAM; }
    if (checkbox == nullptr || checkbox->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UICheckBox *>(checkbox->view)->SetImages(checkedPath, uncheckedPath);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Checkbox_SetOnChangeListener(OH_UI_ViewHandle *checkbox, OH_UI_OnChangeCallback callback)
{
    if (SafeGetViewType(checkbox) != OHOS::UI_CHECK_BOX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return SetWidgetListener<CapiCheckboxChangeListener>(checkbox, callback, &OHOS::UICheckBox::SetOnChangeListener);
}

OH_UI_ErrCode OH_UI_Checkbox_SetSelectedStateColor(OH_UI_ViewHandle *checkbox, uint32 color)
{
    if (SafeGetViewType(checkbox) != OHOS::UI_CHECK_BOX) { return OH_UI_ERR_INVALID_PARAM; }
    if (checkbox == nullptr || checkbox->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UICheckBox *>(checkbox->view)->SetSelectedStateColor(UintToColorType(color));
    return OH_UI_ERR_OK;
}

/* ===== Toggle operations ===== */

OH_UI_ViewHandle *OH_UI_Toggle_Create(void)
{
    OHOS::UIToggleButton *toggle = new (std::nothrow) OHOS::UIToggleButton();
    if (toggle == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete toggle;
        return nullptr;
    }
    handle->view = toggle;
    handle->ownsView = true;
    return handle;
}

OH_UI_ErrCode OH_UI_Toggle_SetState(OH_UI_ViewHandle *toggle, boolean state)
{
    if (SafeGetViewType(toggle) != OHOS::UI_TOGGLE_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Route through the extension module so any change callback installed via
       OH_UI_Toggle_SetOnChangeListener is suppressed for this programmatic
       state change (only user-interaction flips should notify). When no
       listener was installed, the helper simply calls native SetState. */
    return OHOS::UiCapi::SetToggleStateSuppressed(toggle, state);
}

OH_UI_ErrCode OH_UI_Toggle_GetState(OH_UI_ViewHandle *toggle, boolean *state)
{
    if (SafeGetViewType(toggle) != OHOS::UI_TOGGLE_BUTTON || state == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *state = static_cast<OHOS::UIToggleButton *>(toggle->view)->GetState();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Toggle_EnableRtl(OH_UI_ViewHandle *toggle, boolean enable)
{
    if (SafeGetViewType(toggle) != OHOS::UI_TOGGLE_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIToggleButton *>(toggle->view)->EnableRtl(enable);
    return OH_UI_ERR_OK;
}

/* ===== SwipeView operations ===== */

OH_UI_ViewHandle *OH_UI_SwipeView_Create(void)
{
    OHOS::UISwipeView *swipe = new (std::nothrow) OHOS::UISwipeView();
    if (swipe == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete swipe;
        return nullptr;
    }
    handle->view = swipe;
    handle->ownsView = true;
    return handle;
}

OH_UI_ErrCode OH_UI_SwipeView_SetDirection(OH_UI_ViewHandle *swipeView, OH_UI_SwipeDirection direction)
{
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t dir = (direction == OH_UI_SWIPE_DIRECTION_VERTICAL)
        ? OHOS::UISwipeView::VERTICAL : OHOS::UISwipeView::HORIZONTAL;
    static_cast<OHOS::UISwipeView *>(swipeView->view)->SetDirection(dir);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_SwipeView_AddPage(OH_UI_ViewHandle *swipeView, OH_UI_ViewHandle *page)
{
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_View_AddChild(swipeView, page);
}

OH_UI_ErrCode OH_UI_SwipeView_SetCurrentPage(OH_UI_ViewHandle *swipeView, int32 index)
{
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW || index < 0 || index > UINT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISwipeView *>(swipeView->view)->SetCurrentPage(static_cast<uint16_t>(index));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_SwipeView_GetCurrentPage(OH_UI_ViewHandle *swipeView, int32 *index)
{
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW || index == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *index = static_cast<int32>(static_cast<OHOS::UISwipeView *>(swipeView->view)->GetCurrentPage());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_SwipeView_SetLoopState(OH_UI_ViewHandle *swipeView, boolean loop)
{
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISwipeView *>(swipeView->view)->SetLoopState(loop);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_SwipeView_SetOnSwipeListener(OH_UI_ViewHandle *swipeView, OH_UI_OnSwipeCallback callback)
{
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return SetWidgetListener<CapiSwipeListener>(swipeView, callback, &OHOS::UISwipeView::SetOnSwipeListener);
}

OH_UI_ErrCode OH_UI_SwipeView_SetBlankSize(OH_UI_ViewHandle *swipeView, uint16 size)
{
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISwipeView *>(swipeView->view)->SetBlankSize(size);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_SwipeView_SetAnimatorTime(OH_UI_ViewHandle *swipeView, uint16 timeMs)
{
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISwipeView *>(swipeView->view)->SetAnimatorTime(timeMs);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_SwipeView_InsertPage(OH_UI_ViewHandle *swipeView,
    OH_UI_ViewHandle *afterPage, OH_UI_ViewHandle *newPage)
{
    OHOS::UIView *nativePage = OHOS::UiCapi::GetView(newPage);
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW || nativePage == nullptr ||
        nativePage->GetParent() != nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *previous = OHOS::UiCapi::GetView(afterPage);
    if (afterPage != nullptr && (previous == nullptr || previous->GetParent() != swipeView->view)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    for (OHOS::UIView *ancestor = swipeView->view; ancestor != nullptr; ancestor = ancestor->GetParent()) {
        if (ancestor == nativePage) {
            return OH_UI_ERR_INVALID_PARAM;
        }
    }
    static_cast<OHOS::UISwipeView *>(swipeView->view)->Insert(previous, nativePage);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_SwipeView_RemovePage(OH_UI_ViewHandle *swipeView, OH_UI_ViewHandle *page)
{
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_View_RemoveChild(swipeView, page);
}

OH_UI_ErrCode OH_UI_SwipeView_SetAlignMode(OH_UI_ViewHandle *swipeView, OH_UI_SwipeAlignMode mode)
{
    if (SafeGetViewType(swipeView) != OHOS::UI_SWIPE_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UISwipeView *>(swipeView->view)->SetAlignMode(ToInternalSwipeAlignMode(mode));
    return OH_UI_ERR_OK;
}

/* ===== ScrollView operations ===== */

OH_UI_ViewHandle *OH_UI_ScrollView_Create(void)
{
    OHOS::UIScrollView *scroll = new (std::nothrow) OHOS::UIScrollView();
    if (scroll == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete scroll;
        return nullptr;
    }
    handle->view = scroll;
    handle->ownsView = true;
    return handle;
}

OH_UI_ErrCode OH_UI_ScrollView_ScrollBy(OH_UI_ViewHandle *scrollView, int32 offsetX, int32 offsetY)
{
    if (SafeGetViewType(scrollView) != OHOS::UI_SCROLL_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIScrollView *>(scrollView->view)->ScrollBy(
        static_cast<int16_t>(offsetX), static_cast<int16_t>(offsetY));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ScrollView_SetHorizontalScrollEnabled(OH_UI_ViewHandle *scrollView, boolean enabled)
{
    if (SafeGetViewType(scrollView) != OHOS::UI_SCROLL_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIScrollView *>(scrollView->view)->SetHorizontalScrollState(enabled);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ScrollView_SetVerticalScrollEnabled(OH_UI_ViewHandle *scrollView, boolean enabled)
{
    if (SafeGetViewType(scrollView) != OHOS::UI_SCROLL_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIScrollView *>(scrollView->view)->SetVerticalScrollState(enabled);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ScrollView_SetOnScrollListener(OH_UI_ViewHandle *scrollView, OH_UI_OnScrollCallback callback)
{
    if (SafeGetViewType(scrollView) != OHOS::UI_SCROLL_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return SetWidgetListener<CapiScrollListener>(scrollView, callback, &OHOS::UIScrollView::RegisterScrollListener);
}

OH_UI_ErrCode OH_UI_ScrollView_GetHorizontalScrollState(OH_UI_ViewHandle *scrollView, boolean *enabled)
{
    if (SafeGetViewType(scrollView) != OHOS::UI_SCROLL_VIEW || enabled == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *enabled = static_cast<OHOS::UIScrollView *>(scrollView->view)->GetHorizontalScrollState();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ScrollView_GetVerticalScrollState(OH_UI_ViewHandle *scrollView, boolean *enabled)
{
    if (SafeGetViewType(scrollView) != OHOS::UI_SCROLL_VIEW || enabled == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *enabled = static_cast<OHOS::UIScrollView *>(scrollView->view)->GetVerticalScrollState();
    return OH_UI_ERR_OK;
}

/* ===== SurfaceView operations ===== */

OH_UI_ViewHandle *OH_UI_SurfaceView_Create(void)
{
#ifdef ENABLE_WINDOW
    OHOS::UISurfaceView *surface = new (std::nothrow) OHOS::UISurfaceView();
    if (surface == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete surface;
        return nullptr;
    }
    handle->view = surface;
    handle->ownsView = true;
    handle->capiViewType = CapiViewType::SURFACE;
    return handle;
#else
    return nullptr;
#endif
}

void *OH_UI_SurfaceView_GetSurface(OH_UI_ViewHandle *surfaceView)
{
#ifdef ENABLE_WINDOW
    if (GetAdaptedView<OHOS::UISurfaceView>(surfaceView, CapiViewType::SURFACE) == nullptr) {
        return nullptr;
    }
    return static_cast<OHOS::UISurfaceView *>(surfaceView->view)->GetSurface();
#else
    (void)surfaceView;
    return nullptr;
#endif
}

/* ===== Sibling relative positioning (gap #1) ===== */

OH_UI_ErrCode OH_UI_View_SetViewId(OH_UI_ViewHandle *view, const char *id)
{
    if (OHOS::UiCapi::GetView(view) == nullptr || view->temporary) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Replace any prior stable copy. Free after switching the native pointer
       so the native view never holds a freed buffer. */
    char *newId = nullptr;
    if (id != nullptr) {
        size_t len = std::strlen(id);
        newId = new (std::nothrow) char[len + 1];
        if (newId == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        if (len != 0 && memcpy_s(newId, len + 1, id, len) != EOK) {
            delete[] newId;
            return OH_UI_ERR_INVALID_PARAM;
        }
        newId[len] = '\0';
    }
    view->view->SetViewId(newId);
    if (view->viewId != nullptr) {
        delete[] view->viewId;
    }
    view->viewId = newId;
    return OH_UI_ERR_OK;
}

/* Store a stable copy of siblingId in the handle so CONFIG_DYNAMIC_LAYOUT's
   AddRelativeInfo (which borrows the raw pointer) does not dangle when the
   caller frees its buffer. Returns the stable pointer or nullptr on OOM. */
static const char *StashSiblingId(OH_UI_ViewHandle *view, const char *siblingId)
{
    if (view == nullptr || siblingId == nullptr) {
        return nullptr;
    }
    size_t len = std::strlen(siblingId);
    char *copy = new (std::nothrow) char[len + 1];
    if (copy == nullptr) {
        return nullptr;
    }
    if (len != 0 && memcpy_s(copy, len + 1, siblingId, len) != EOK) {
        delete[] copy;
        return nullptr;
    }
    copy[len] = '\0';
    /* Grow the array (simple realloc pattern). */
    char **grown = new (std::nothrow) char *[view->ownedSiblingIdCount + 1]();
    if (grown == nullptr) {
        delete[] copy;
        return nullptr;
    }
    for (uint32_t i = 0; i < view->ownedSiblingIdCount; i++) {
        grown[i] = view->ownedSiblingIds[i];
    }
    grown[view->ownedSiblingIdCount] = copy;
    delete[] view->ownedSiblingIds;
    view->ownedSiblingIds = grown;
    view->ownedSiblingIdCount++;
    return copy;
}

OH_UI_ErrCode OH_UI_View_AlignToSibling(OH_UI_ViewHandle *view, OH_UI_SiblingAlign align,
                                        const char *siblingId, int32 offset)
{
    if (view == nullptr || view->view == nullptr || view->kind != OH_UI_KIND_VIEW || siblingId == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Validate offset fits int16_t: native API takes int16_t, so values
       outside [-32768, 32767] would silently truncate. */
    if (offset < INT16_MIN || offset > INT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = view->view;
    /* Pre-checks: must have a parent and the sibling must exist in it.
       Native AlignXToSibling silently no-ops when parent/sibling is missing;
       the C wrapper must surface that as an error, not a silent OK. */
    OHOS::UIView *parent = v->GetParent();
    if (parent == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *sib = parent->GetChildById(siblingId);
    if (sib == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* GetChildById searches recursively into grandchildren; require the
       found sibling to be a DIRECT child of the same parent (true sibling),
       not a niece/nephew. Also reject self-match. */
    if (sib == v || sib->GetParent() != parent) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Stash a stable copy so CONFIG_DYNAMIC_LAYOUT's AddRelativeInfo
       (which borrows the raw pointer) does not dangle. */
    const char *stableId = StashSiblingId(view, siblingId);
    if (stableId == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    int16_t off = static_cast<int16_t>(offset);
    switch (align) {
        case OH_UI_SIBLING_ALIGN_LEFT:
            v->AlignLeftToSibling(stableId, off);
            break;
        case OH_UI_SIBLING_ALIGN_RIGHT:
            v->AlignRightToSibling(stableId, off);
            break;
        case OH_UI_SIBLING_ALIGN_TOP:
            v->AlignTopToSibling(stableId, off);
            break;
        case OH_UI_SIBLING_ALIGN_BOTTOM:
            v->AlignBottomToSibling(stableId, off);
            break;
        case OH_UI_SIBLING_ALIGN_HOR_CENTER:
            v->AlignHorCenterToSibling(stableId, off);
            break;
        case OH_UI_SIBLING_ALIGN_VER_CENTER:
            v->AlignVerCenterToSibling(stableId, off);
            break;
        default:
            return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_LayoutToSibling(OH_UI_ViewHandle *view, OH_UI_SiblingLayout layout,
                                         const char *siblingId, int32 offset)
{
    if (view == nullptr || view->view == nullptr || view->kind != OH_UI_KIND_VIEW || siblingId == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (offset < INT16_MIN || offset > INT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = view->view;
    OHOS::UIView *parent = v->GetParent();
    if (parent == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *sib = parent->GetChildById(siblingId);
    if (sib == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (sib == v || sib->GetParent() != parent) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    const char *stableId = StashSiblingId(view, siblingId);
    if (stableId == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    int16_t off = static_cast<int16_t>(offset);
    switch (layout) {
        case OH_UI_SIBLING_LAYOUT_LEFT:
            v->LayoutLeftToSibling(stableId, off);
            break;
        case OH_UI_SIBLING_LAYOUT_RIGHT:
            v->LayoutRightToSibling(stableId, off);
            break;
        case OH_UI_SIBLING_LAYOUT_TOP:
            v->LayoutTopToSibling(stableId, off);
            break;
        case OH_UI_SIBLING_LAYOUT_BOTTOM:
            v->LayoutBottomToSibling(stableId, off);
            break;
        default:
            return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_ERR_OK;
}

/* ===== Component-level invalidate (gap #3) ===== */

OH_UI_ErrCode OH_UI_View_Invalidate(OH_UI_ViewHandle *view)
{
    if (view == nullptr || view->view == nullptr || view->kind != OH_UI_KIND_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->view->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_InvalidateRect(OH_UI_ViewHandle *view, int32 x, int32 y, int32 w, int32 h)
{
    if (view == nullptr || view->view == nullptr || view->kind != OH_UI_KIND_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Reject negative extent; zero extent is a legitimate no-op. */
    if (w < 0 || h < 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (w == 0 || h == 0) {
        return OH_UI_ERR_OK;
    }
    /* Transformed views (self or any ancestor has an active transform):
       GetOrigRect returns the pre-transform AABB and the local->root
       translation would map to the wrong screen pixels. Rather than silently
       repaint the wrong area, return NOT_SUPPORTED and document that callers
       should use OH_UI_View_Invalidate() for transformed subtrees.
       Use IsTransInvalid() (returns false when an active TransformMap
       exists) instead of checking only UI_TEXTURE_MAPPER type, because
       plain UIView::Rotate/Scale/Shear also create transforms without
       changing the view type. Walk the parent chain to catch ancestor
       transforms too. */
    OHOS::UIView *v = view->view;
    if (!v->IsTransInvalid()) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    for (OHOS::UIView *p = v->GetParent(); p != nullptr; p = p->GetParent()) {
        if (!p->IsTransInvalid()) {
            return OH_UI_ERR_NOT_SUPPORTED;
        }
    }
    /* GetOrigRect() returns the view's rect in ROOT coordinates, including
       ancestor offsets + padding + border (but NOT transforms, rejected
       above). Use int64 intermediates so int32 inputs near INT32_MAX cannot
       overflow when adding orig+x or left+w-1. */
    OHOS::Rect orig = v->GetOrigRect();
    int64_t left = static_cast<int64_t>(orig.GetLeft()) + static_cast<int64_t>(x);
    int64_t top = static_cast<int64_t>(orig.GetTop()) + static_cast<int64_t>(y);
    /* Rect is inclusive on right/bottom: width w => right = left + w - 1. */
    int64_t right = left + static_cast<int64_t>(w) - 1;
    int64_t bottom = top + static_cast<int64_t>(h) - 1;
    /* Clamp to the view's own origRect (local rect cannot exceed the view). */
    int64_t oLeft = orig.GetLeft();
    int64_t oTop = orig.GetTop();
    int64_t oRight = orig.GetRight();
    int64_t oBottom = orig.GetBottom();
    if (left < oLeft) {
        left = oLeft;
    }
    if (top < oTop) {
        top = oTop;
    }
    if (right > oRight) {
        right = oRight;
    }
    if (bottom > oBottom) {
        bottom = oBottom;
    }
    if (left > right || top > bottom) {
        /* Fully outside the view after clamp: nothing to repaint. */
        return OH_UI_ERR_OK;
    }
    /* Narrowing to int16_t is safe: orig is int16_t-derived and we clamped
       into [orig.left..orig.right]; native Rect uses int16_t. */
    OHOS::Rect rootRect(static_cast<int16_t>(left), static_cast<int16_t>(top),
                        static_cast<int16_t>(right), static_cast<int16_t>(bottom));
    v->InvalidateRect(rootRect);
    return OH_UI_ERR_OK;
}

/* ===== Generic style setter (gap #6 base) ===== */

OH_UI_ErrCode OH_UI_View_SetStyleEx(OH_UI_ViewHandle *view, OH_UI_StyleKey key, int64 value)
{
    if (view == nullptr || view->view == nullptr || view->kind != OH_UI_KIND_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t nativeKey = 0;
    if (!MapStyleKey(key, nativeKey)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->view->SetStyle(nativeKey, value);
    /* Base UIView::SetStyle does not refresh; trigger a repaint so style
       changes (color/radius) are visible. Text views override SetStyle to
       re-measure, this Invalidate is a no-op extra for them. */
    view->view->Invalidate();
    return OH_UI_ERR_OK;
}

/* ===== Focus + key dispatch (gap #9) ===== */

OH_UI_ErrCode OH_UI_View_SetFocusable(OH_UI_ViewHandle *view, boolean focusable)
{
    if (view == nullptr || view->view == nullptr || view->kind != OH_UI_KIND_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->view->SetFocusable(focusable);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_IsFocusable(OH_UI_ViewHandle *view, boolean *focusable)
{
    if (view == nullptr || view->view == nullptr || view->kind != OH_UI_KIND_VIEW || focusable == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *focusable = view->view->IsFocusable();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_RequestFocus(OH_UI_ViewHandle *view)
{
    if (view == nullptr || view->view == nullptr || view->kind != OH_UI_KIND_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = view->view;
    /* Pre-check: native FocusManager::RequestFocus returns false for
       non-focusable or hidden views, but UIView::RequestFocus is void.
       Use FocusManager directly to get the bool result and avoid a silent OK
       on a non-focusable/hidden view. */
    if (!v->IsFocusable() || !v->IsVisible()) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::FocusManager *fm = OHOS::FocusManager::GetInstance();
    if (fm == nullptr) {
        /* Focus subsystem not initialized. */
        return OH_UI_ERR_INIT;
    }
    if (!fm->RequestFocus(v)) {
        return OH_UI_ERR_UNKNOWN;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_RootView_SetOnKeyEventListener(OH_UI_OnKeyEventListener callback)
{
    OHOS::RootView *root = OHOS::RootView::GetInstance();
    if (root == nullptr) {
        return OH_UI_ERR_INIT;
    }
    /* Use the single static-lifetime adapter. RootView borrows the pointer
       and never deletes it, so a static adapter is correct (no leak, no UAF
       on Clear). Just swap the snapshotted callback. */
    CapiRootKeyEventListener &adapter = RootKeyListener();
    if (callback == nullptr) {
        adapter.SetCallback(nullptr);
        root->ClearOnKeyActListener();
        return OH_UI_ERR_OK;
    }
    adapter.SetCallback(callback);
    root->SetOnKeyActListener(&adapter);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_RootView_ClearOnKeyEventListener(void)
{
    OHOS::RootView *root = OHOS::RootView::GetInstance();
    if (root == nullptr) {
        return OH_UI_ERR_INIT;
    }
    RootKeyListener().SetCallback(nullptr);
    root->ClearOnKeyActListener();
    return OH_UI_ERR_OK;
}

/* ===== Runtime font registration (gap #2) ===== */

OH_UI_ErrCode OH_UI_Font_SetFontPath(const char *path)
{
    if (path == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Normalize: the vector backend concatenates ttfDir_ + ttfName directly,
       so a missing trailing '/' produces an invalid path and FT_New_Face
       fails at RegisterFont time. Append '/' if absent. */
    std::string normalized = path;
    if (normalized.empty()) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (normalized.back() != '/') {
        normalized.push_back('/');
    }
    OHOS::UIFont *font = OHOS::UIFont::GetInstance();
    if (font == nullptr) {
        return OH_UI_ERR_INIT;
    }
    /* Verify the backend is the vector font engine: SetFontPath only
       meaningful for vector fonts (bitmap backend does not load TTFs).
       GetFont() returns the concrete BaseFont; IsVectorFont() distinguishes
       the backends. Do NOT forward to a bitmap backend (would be a false OK
       since the bitmap SetFontPath is effectively a no-op for TTFs). */
    OHOS::BaseFont *backend = font->GetFont();
    if (backend == nullptr || !backend->IsVectorFont()) {
        return OH_UI_ERR_INIT;
    }
    /* SetFontPath only validates NULL; an invalid dir returns OK and the
       failure surfaces at RegisterFont. Forward the native result code. */
    int8_t rc = backend->SetFontPath(normalized.c_str(), OHOS::BaseFont::VECTOR_FONT);
    if (rc != 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Font_RegisterFont(const char *ttfName)
{
    if (ttfName == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIFont *font = OHOS::UIFont::GetInstance();
    if (font == nullptr) {
        return OH_UI_ERR_INIT;
    }
    OHOS::BaseFont *backend = font->GetFont();
    /* Engine actually initialized AND vector backend (bitmap backend cannot
       load TTFs; its RegisterFontInfo returns 0 = failure, which would be
       misread as success if we only checked GetFont()!=null). */
    if (backend == nullptr || !backend->IsVectorFont()) {
        return OH_UI_ERR_INIT;
    }
    /* The vector backend BORROWS ttfName; keep a stable copy. Re-registering
       the same name returns the existing id (the backend dedups by name). */
    const char *stable = StableFontName(ttfName);
    /* shaping=0: no complex shaping (lite backend does not ship a shaper
       unless ENABLE_SHAPING=1; passing 0 matches the default ttf entry). */
    uint8_t ttfId = backend->RegisterFontInfo(stable, 0);
    if (ttfId == FONT_INVALID_TTF_ID) {
        /* FT_New_Face failed (missing file / bad font) -> surface failure. */
        return OH_UI_ERR_UNKNOWN;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Font_UnregisterFont(const char *ttfName)
{
    if (ttfName == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIFont *font = OHOS::UIFont::GetInstance();
    if (font == nullptr) {
        return OH_UI_ERR_INIT;
    }
    OHOS::BaseFont *backend = font->GetFont();
    if (backend == nullptr || !backend->IsVectorFont()) {
        return OH_UI_ERR_INIT;
    }
    /* Match by the same stable string the register call used; if the name
       was never registered natively, UnregisterFontInfo returns
       FONT_INVALID_TTF_ID. */
    const char *stable = StableFontName(ttfName);
    uint8_t rc = backend->UnregisterFontInfo(stable);
    if (rc == FONT_INVALID_TTF_ID) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Note: the stable string is intentionally retained in the registry to
       avoid dangling references from labels that still hold the font name;
       it is process-lifetime storage (small set). Unregistering a font that
       is still referenced by live labels may leave dangling internal face
       references -- callers should update/destroy dependent labels first. */
    return OH_UI_ERR_OK;
}

/* ===== Progress widget (gaps #4, #8) ===== */

OH_UI_ViewHandle *OH_UI_BoxProgress_Create(void)
{
    OHOS::UIBoxProgress *prog = new (std::nothrow) OHOS::UIBoxProgress();
    if (prog == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete prog;
        return nullptr;
    }
    handle->view = prog;
    handle->ownsView = true;
    return handle;
}

OH_UI_ViewHandle *OH_UI_CircleProgress_Create(void)
{
    OHOS::UICircleProgress *prog = new (std::nothrow) OHOS::UICircleProgress();
    if (prog == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete prog;
        return nullptr;
    }
    handle->view = prog;
    handle->ownsView = true;
    return handle;
}

OH_UI_ErrCode OH_UI_Progress_SetValue(OH_UI_ViewHandle *progress, int32 value)
{
    if (progress == nullptr || progress->view == nullptr || !IsProgressHandle(progress)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIAbstractProgress *p = static_cast<OHOS::UIAbstractProgress *>(progress->view);
    /* Step quantization (gap G-05): when a step > 1 is configured, quantize
       the displayed value down to the nearest step multiple (relative to
       rangeMin) before the native SetValue. When step == 1 (default, no
       SetStep called) the quantization is a no-op and the original 6.0
       behavior is preserved exactly. */
    uint32_t step = p->GetStep();
    int32_t v = value;
    if (step > 1) {
        int32_t rangeMin = p->GetRangeMin();
        int32_t rel = value - rangeMin;
        int32_t q = (rel >= 0) ? (rel / static_cast<int32_t>(step)) * static_cast<int32_t>(step)
                               : -((-rel) / static_cast<int32_t>(step)) * static_cast<int32_t>(step);
        v = rangeMin + q;
    }
    p->SetValue(v);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Progress_SetRange(OH_UI_ViewHandle *progress, int32 rangeMax, int32 rangeMin)
{
    if (progress == nullptr || progress->view == nullptr || !IsProgressHandle(progress)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIAbstractProgress *>(progress->view)->SetRange(rangeMax, rangeMin);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Progress_GetValue(OH_UI_ViewHandle *progress, int32 *value)
{
    if (progress == nullptr || progress->view == nullptr || value == nullptr || !IsProgressHandle(progress)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *value = static_cast<OHOS::UIAbstractProgress *>(progress->view)->GetValue();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_CircleProgress_SetRadius(OH_UI_ViewHandle *progress, int32 radius)
{
    if (progress == nullptr || progress->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (SafeGetViewType(progress) != OHOS::UI_CIRCLE_PROGRESS) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Native SetRadius takes uint16_t; reject <=0 and >UINT16_MAX to prevent
       silent truncation (e.g. 70000 would become 4464 and look valid). */
    if (radius <= 0 || radius > UINT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UICircleProgress *>(progress->view)->SetRadius(static_cast<uint16_t>(radius));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_CircleProgress_SetCenterPosition(OH_UI_ViewHandle *progress, int32 x, int32 y)
{
    if (progress == nullptr || progress->view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (SafeGetViewType(progress) != OHOS::UI_CIRCLE_PROGRESS) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Native SetCenterPosition takes int16_t x/y; reject out-of-range values
       to prevent silent truncation. */
    if (x < INT16_MIN || x > INT16_MAX || y < INT16_MIN || y > INT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UICircleProgress *>(progress->view)->SetCenterPosition(
        static_cast<int16_t>(x), static_cast<int16_t>(y));
    /* Repaint so the moved ring is redrawn at its new center (avoids the
       quarter-arc artifact when the view rect is not invalidated). */
    progress->view->Invalidate();
    return OH_UI_ERR_OK;
}

/* Foreground/background style key mapping per progress type:
   - Box:  fill color = STYLE_BACKGROUND_COLOR on foreground style;
          track color = STYLE_BACKGROUND_COLOR on background style.
   - Circle: line color = STYLE_LINE_COLOR on foreground style;
             track ring color = STYLE_LINE_COLOR on background style.
   Expose high-level color setters that do the right mapping internally so
   callers do not have to know the per-type key. */
OH_UI_ErrCode OH_UI_Progress_SetColor(OH_UI_ViewHandle *progress, uint32 color)
{
    if (progress == nullptr || progress->view == nullptr || !IsProgressHandle(progress)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIAbstractProgress *p = static_cast<OHOS::UIAbstractProgress *>(progress->view);
    if (SafeGetViewType(progress) == OHOS::UI_CIRCLE_PROGRESS) {
        p->SetForegroundStyle(OHOS::STYLE_LINE_COLOR, static_cast<int64_t>(color));
    } else {
        p->SetForegroundStyle(OHOS::STYLE_BACKGROUND_COLOR, static_cast<int64_t>(color));
    }
    p->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Progress_SetBackgroundColor(OH_UI_ViewHandle *progress, uint32 color)
{
    if (progress == nullptr || progress->view == nullptr || !IsProgressHandle(progress)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIAbstractProgress *p = static_cast<OHOS::UIAbstractProgress *>(progress->view);
    if (SafeGetViewType(progress) == OHOS::UI_CIRCLE_PROGRESS) {
        p->SetBackgroundStyle(OHOS::STYLE_LINE_COLOR, static_cast<int64_t>(color));
    } else {
        p->SetBackgroundStyle(OHOS::STYLE_BACKGROUND_COLOR, static_cast<int64_t>(color));
    }
    p->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Progress_SetCapType(OH_UI_ViewHandle *progress, OH_UI_CapType cap)
{
    if (progress == nullptr || progress->view == nullptr || !IsProgressHandle(progress)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Reject invalid enum values: only OH_UI_CAP_NONE and OH_UI_CAP_ROUND
       are valid. Do NOT silently map unknown values to CAP_NONE. */
    OHOS::CapType nativeCap;
    switch (cap) {
        case OH_UI_CAP_NONE:
            nativeCap = OHOS::CAP_NONE;
            break;
        case OH_UI_CAP_ROUND:
            nativeCap = OHOS::CAP_ROUND;
            break;
        default:
            return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIAbstractProgress *>(progress->view)->SetCapType(nativeCap);
    progress->view->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Progress_SetBorderRadius(OH_UI_ViewHandle *progress, int32 radius)
{
    if (progress == nullptr || progress->view == nullptr || !IsProgressHandle(progress)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (radius < 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIAbstractProgress *p = static_cast<OHOS::UIAbstractProgress *>(progress->view);
    /* Apply to both track and fill so the corners match (box progress). For
       circle progress STYLE_BORDER_RADIUS has no visual effect. */
    p->SetBackgroundStyle(OHOS::STYLE_BORDER_RADIUS, static_cast<int64_t>(radius));
    p->SetForegroundStyle(OHOS::STYLE_BORDER_RADIUS, static_cast<int64_t>(radius));
    p->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Progress_SetOpacity(OH_UI_ViewHandle *progress, uint8 opacity)
{
    if (progress == nullptr || progress->view == nullptr || !IsProgressHandle(progress)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIAbstractProgress *p = static_cast<OHOS::UIAbstractProgress *>(progress->view);
    if (SafeGetViewType(progress) == OHOS::UI_CIRCLE_PROGRESS) {
        p->SetForegroundStyle(OHOS::STYLE_LINE_OPA, static_cast<int64_t>(opacity));
    } else {
        p->SetForegroundStyle(OHOS::STYLE_BACKGROUND_OPA, static_cast<int64_t>(opacity));
    }
    p->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Progress_SetBackgroundStyle(OH_UI_ViewHandle *progress, OH_UI_StyleKey key, int64 value)
{
    if (progress == nullptr || progress->view == nullptr || !IsProgressHandle(progress)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t nativeKey = 0;
    if (!MapStyleKey(key, nativeKey)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIAbstractProgress *>(progress->view)->SetBackgroundStyle(nativeKey, value);
    progress->view->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Progress_SetForegroundStyle(OH_UI_ViewHandle *progress, OH_UI_StyleKey key, int64 value)
{
    if (progress == nullptr || progress->view == nullptr || !IsProgressHandle(progress)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t nativeKey = 0;
    if (!MapStyleKey(key, nativeKey)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIAbstractProgress *>(progress->view)->SetForegroundStyle(nativeKey, value);
    progress->view->Invalidate();
    return OH_UI_ERR_OK;
}

/* ===== TimePicker widget (gap #5) ===== */

OH_UI_ViewHandle *OH_UI_TimePicker_Create(void)
{
    OHOS::UITimePicker *picker = new (std::nothrow) OHOS::UITimePicker();
    if (picker == nullptr) {
        return nullptr;
    }
    /* Non-zero default item height: native default itemsHeight_ is 0 ->
       blank wheel. SetItemHeight here rebuilds child pickers. */
    picker->SetItemHeight(DEFAULT_PICKER_ITEM_HEIGHT);
    OH_UI_ViewHandle *handle = new (std::nothrow) OH_UI_ViewHandle();
    if (handle == nullptr) {
        delete picker;
        return nullptr;
    }
    handle->view = picker;
    handle->ownsView = true;
    return handle;
}

OH_UI_ErrCode OH_UI_TimePicker_SetSelected(OH_UI_ViewHandle *timePicker, const char *value)
{
    if (timePicker == nullptr || timePicker->view == nullptr || value == nullptr ||
        SafeGetViewType(timePicker) != OHOS::UI_TIME_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (!static_cast<OHOS::UITimePicker *>(timePicker->view)->SetSelected(value)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TimePicker_SetItemHeight(OH_UI_ViewHandle *timePicker, int32 height)
{
    if (timePicker == nullptr || timePicker->view == nullptr || SafeGetViewType(timePicker) != OHOS::UI_TIME_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Reject non-positive AND out-of-int16-range: native SetItemHeight takes
       int16_t unconditionally + RefreshTimePicker, so 65536 would truncate
       to 0 and blank the wheel. Validate 1..INT16_MAX before the cast. */
    if (height <= 0 || height > INT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITimePicker *>(timePicker->view)->SetItemHeight(static_cast<int16_t>(height));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TimePicker_SetTextColor(OH_UI_ViewHandle *timePicker, uint32 backgroundColor,
                                            uint32 highlightColor)
{
    if (timePicker == nullptr || timePicker->view == nullptr || SafeGetViewType(timePicker) != OHOS::UI_TIME_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITimePicker *>(timePicker->view)->SetTextColor(
        UintToColorType(backgroundColor), UintToColorType(highlightColor));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TimePicker_SetBackgroundFont(OH_UI_ViewHandle *timePicker, const char *fontName, int32 fontSize)
{
    if (timePicker == nullptr || timePicker->view == nullptr || SafeGetViewType(timePicker) != OHOS::UI_TIME_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITimePicker *>(timePicker->view)->SetBackgroundFont(fontName, static_cast<uint8_t>(fontSize));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TimePicker_SetHighlightFont(OH_UI_ViewHandle *timePicker, const char *fontName, int32 fontSize)
{
    if (timePicker == nullptr || timePicker->view == nullptr || SafeGetViewType(timePicker) != OHOS::UI_TIME_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITimePicker *>(timePicker->view)->SetHighlightFont(fontName, static_cast<uint8_t>(fontSize));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TimePicker_EnableSecond(OH_UI_ViewHandle *timePicker, boolean enable)
{
    if (timePicker == nullptr || timePicker->view == nullptr || SafeGetViewType(timePicker) != OHOS::UI_TIME_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITimePicker *>(timePicker->view)->EnableSecond(enable);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TimePicker_SetLoopState(OH_UI_ViewHandle *timePicker, uint8 pickerType, boolean loop)
{
    if (timePicker == nullptr || timePicker->view == nullptr || SafeGetViewType(timePicker) != OHOS::UI_TIME_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UITimePicker *>(timePicker->view)->SetLoopState(pickerType, loop);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TimePicker_SetOnSelectedListener(OH_UI_ViewHandle *timePicker, OH_UI_OnSelectedCallback callback)
{
    if (SafeGetViewType(timePicker) != OHOS::UI_TIME_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return SetWidgetListener<CapiTimePickerSelectedListener>(
        timePicker, callback, &OHOS::UITimePicker::RegisterSelectedListener);
}

/* ===== Text style keys (gap #6) ===== */

OH_UI_ErrCode OH_UI_Label_SetStyle(OH_UI_ViewHandle *label, OH_UI_StyleKey key, int64 value)
{
    if (label == nullptr || label->view == nullptr || SafeGetViewType(label) != OHOS::UI_LABEL) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t nativeKey = 0;
    if (!MapStyleKey(key, nativeKey)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* UILabel::SetStyle overrides the base and calls RefreshLabel(), so the
       text re-measures for LINE_HEIGHT / LINE_SPACE / LETTER_SPACE. */
    static_cast<OHOS::UILabel *>(label->view)->SetStyle(nativeKey, value);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_SetStyle(OH_UI_ViewHandle *editText, OH_UI_StyleKey key, int64 value)
{
    if (editText == nullptr || editText->view == nullptr ||
        SafeGetViewType(editText) != OHOS::UI_EDIT_TEXT) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t nativeKey = 0;
    if (!MapStyleKey(key, nativeKey)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* UIEditText::SetStyle overrides the base and calls RefreshText(). */
    static_cast<OHOS::UIEditText *>(editText->view)->SetStyle(nativeKey, value);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ScrollView_SetScrollBarSide(OH_UI_ViewHandle *scrollView, OH_UI_ScrollBarSide side)
{
    auto *scroll = TypedView<OHOS::UIScrollView, OHOS::UI_SCROLL_VIEW>(scrollView);
    if (scroll == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t nativeSide;
    switch (side) {
        case OH_UI_SCROLL_BAR_SIDE_LEFT:
            nativeSide = OHOS::SCROLL_BAR_LEFT_SIDE;
            break;
        case OH_UI_SCROLL_BAR_SIDE_RIGHT:
            nativeSide = OHOS::SCROLL_BAR_RIGHT_SIDE;
            break;
        default:
            return OH_UI_ERR_INVALID_PARAM;
    }
    scroll->SetScrollBarSide(nativeSide);
    scroll->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ScrollView_SetScrollBarCenter(OH_UI_ViewHandle *scrollView, int32 x, int32 y)
{
    auto *scroll = TypedView<OHOS::UIScrollView, OHOS::UI_SCROLL_VIEW>(scrollView);
    if (scroll == nullptr || x < INT16_MIN || x > INT16_MAX || y < INT16_MIN || y > INT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point center;
    center.x = static_cast<int16_t>(x);
    center.y = static_cast<int16_t>(y);
    scroll->SetScrollBarCenter(center);
    scroll->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ScrollView_GetScrollBarWidth(OH_UI_ViewHandle *scrollView, uint32 *width)
{
    auto *scroll = TypedView<OHOS::UIScrollView, OHOS::UI_SCROLL_VIEW>(scrollView);
    if (scroll == nullptr || width == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *width = scroll->GetCapiScrollBarWidth();
    return OH_UI_ERR_OK;
}

OH_UI_ViewHandle *OH_UI_RepeatButton_Create(void)
{
    return OHOS::UiCapi::AdoptView(new (std::nothrow) RepeatButton());
}

OH_UI_ErrCode OH_UI_RepeatButton_SetInterval(OH_UI_ViewHandle *button, uint16 interval)
{
    auto *repeat = TypedView<RepeatButton, OHOS::UI_REPEAT_BUTTON>(button);
    if (repeat == nullptr || interval == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    repeat->SetInterval(interval);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_RepeatButton_GetInterval(OH_UI_ViewHandle *button, uint16 *interval)
{
    auto *repeat = TypedView<RepeatButton, OHOS::UI_REPEAT_BUTTON>(button);
    if (repeat == nullptr || interval == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *interval = repeat->GetInterval();
    return OH_UI_ERR_OK;
}

OH_UI_ViewHandle *OH_UI_LabelButton_Create(void)
{
    return OHOS::UiCapi::AdoptView(new (std::nothrow) LabelButton());
}

OH_UI_ErrCode OH_UI_LabelButton_SetText(OH_UI_ViewHandle *button, const char *text)
{
    auto *labelBtn = TypedView<LabelButton, OHOS::UI_LABEL_BUTTON>(button);
    if (labelBtn == nullptr || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    labelBtn->SetText(text);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_LabelButton_GetText(OH_UI_ViewHandle *button, char *text, uint32 size)
{
    auto *labelBtn = TypedView<LabelButton, OHOS::UI_LABEL_BUTTON>(button);
    if (labelBtn == nullptr || text == nullptr || size == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    const char *src = labelBtn->GetText();
    if (src == nullptr) {
        text[0] = '\0';
        return OH_UI_ERR_OK;
    }
    if (std::strlen(src) + 1 > size) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (memcpy_s(text, size, src, std::strlen(src) + 1) != EOK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_LabelButton_SetLabelPosition(OH_UI_ViewHandle *button, int16 x, int16 y)
{
    auto *labelBtn = TypedView<LabelButton, OHOS::UI_LABEL_BUTTON>(button);
    if (labelBtn == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    labelBtn->SetLabelPosition(x, y);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_LabelButton_SetAlign(OH_UI_ViewHandle *button, OH_UI_TextAlign align)
{
    auto *labelBtn = TypedView<LabelButton, OHOS::UI_LABEL_BUTTON>(button);
    if (labelBtn == nullptr || align < OH_UI_TEXT_ALIGN_LEFT || align > OH_UI_TEXT_ALIGN_RIGHT) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    labelBtn->SetAlign(ToInternalTextAlign(align));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_LabelButton_SetDirect(OH_UI_ViewHandle *button, OH_UI_TextDirect direct)
{
    auto *labelBtn = TypedView<LabelButton, OHOS::UI_LABEL_BUTTON>(button);
    if (labelBtn == nullptr || direct < OH_UI_TEXT_DIRECT_LTR || direct > OH_UI_TEXT_DIRECT_MIXED) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    labelBtn->SetDirect(ToInternalTextDirect(direct));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_LabelButton_SetLabelStyle(OH_UI_ViewHandle *button, OH_UI_StyleKey key, int64 value)
{
    auto *labelBtn = TypedView<LabelButton, OHOS::UI_LABEL_BUTTON>(button);
    if (labelBtn == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t nativeKey = 0;
    if (!MapStyleKey(key, nativeKey)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    labelBtn->SetLabelStyle(nativeKey, value);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_LabelButton_SetTextColor(OH_UI_ViewHandle *button, uint32 color)
{
    auto *labelBtn = TypedView<LabelButton, OHOS::UI_LABEL_BUTTON>(button);
    if (labelBtn == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    labelBtn->SetTextColor(UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_LabelButton_SetFont(OH_UI_ViewHandle *button, const char *name, uint8 size)
{
    auto *labelBtn = TypedView<LabelButton, OHOS::UI_LABEL_BUTTON>(button);
    if (labelBtn == nullptr || name == nullptr || *name == '\0' || size == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    labelBtn->SetFont(name, size);
    return OH_UI_ERR_OK;
}

OH_UI_ViewHandle *OH_UI_ExtendImageView_Create(void)
{
    return CreateAdaptedView<CapiExtendImage>(CapiViewType::EXTEND_IMAGE);
}

OH_UI_ErrCode OH_UI_ExtendImageView_SetSource(OH_UI_ViewHandle *image, const char *path)
{
    if (GetAdaptedView<CapiExtendImage>(image, CapiViewType::EXTEND_IMAGE) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_Image_SetSource(image, path);
}

OH_UI_ErrCode OH_UI_ExtendImageView_SetBitmap(OH_UI_ViewHandle *image, const OH_UI_ImageHeader *header,
                                              const uint8 *pixels, uint32 size)
{
    if (GetAdaptedView<CapiExtendImage>(image, CapiViewType::EXTEND_IMAGE) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_Image_SetBitmap(image, header, pixels, size);
}

OH_UI_ErrCode OH_UI_ExtendImageView_SetCanvas(OH_UI_ViewHandle *image, OH_UI_ViewHandle *canvas)
{
    auto *ext = GetAdaptedView<CapiExtendImage>(image, CapiViewType::EXTEND_IMAGE);
    if (ext == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto *canvasView = TypedView<OHOS::UICanvas, OHOS::UI_CANVAS>(canvas);
    if (canvas != nullptr && canvasView == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    ext->BindCanvas(canvasView);
    return OH_UI_ERR_OK;
}

OH_UI_ViewHandle *OH_UI_XAxis_Create(void)
{
    return CreateAdaptedView<OHOS::UIXAxis>(CapiViewType::X_AXIS);
}

OH_UI_ViewHandle *OH_UI_YAxis_Create(void)
{
    return CreateAdaptedView<OHOS::UIYAxis>(CapiViewType::Y_AXIS);
}

OH_UI_ErrCode OH_UI_Axis_SetMarkNum(OH_UI_ViewHandle *axis, uint16 count)
{
    auto *view = TypedView<Axis, OHOS::UI_AXIS>(axis);
    if (view == nullptr || count == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    const bool isX = axis->capiViewType == CapiViewType::X_AXIS;
    const bool isY = axis->capiViewType == CapiViewType::Y_AXIS;
    if ((isX && count > OHOS::Screen::GetInstance().GetWidth()) ||
        (isY && count > OHOS::Screen::GetInstance().GetHeight())) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetMarkNum(count);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Axis_SetMarkInterval(OH_UI_ViewHandle *axis, float interval)
{
    auto *view = TypedView<Axis, OHOS::UI_AXIS>(axis);
    if (view == nullptr || !std::isfinite(interval) || interval <= 0.0f) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetMarkInterval(interval);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Axis_SetLineColor(OH_UI_ViewHandle *axis, uint32 color)
{
    auto *view = TypedView<Axis, OHOS::UI_AXIS>(axis);
    if (view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->SetLineColor(UintToColorType(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Axis_SetDataRange(OH_UI_ViewHandle *axis, uint16 min, uint16 max)
{
    auto *view = TypedView<Axis, OHOS::UI_AXIS>(axis);
    if (view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (!view->SetDataRange(min, max)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Axis_SetEnableReverse(OH_UI_ViewHandle *axis, bool enable)
{
    auto *view = TypedView<Axis, OHOS::UI_AXIS>(axis);
    if (view == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    view->EnableReverse(enable);
    return OH_UI_ERR_OK;
}

#ifdef __cplusplus
}
#endif
