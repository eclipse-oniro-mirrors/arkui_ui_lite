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

#include "oh_ui_core_ext.h"
#include "oh_ui_capi_internal.h"

#include <components/ui_view.h>
#include <components/ui_view_group.h>
#include <components/root_view.h>
#include <components/ui_image_view.h>
#include <components/ui_texture_mapper.h>
#include <components/ui_checkbox.h>
#include <components/ui_toggle_button.h>
#include <components/ui_box_progress.h>
#include <components/ui_circle_progress.h>
#include <components/ui_abstract_progress.h>
#include <components/ui_edit_text.h>
#include <components/ui_time_picker.h>
#include <animator/animator.h>
#include <events/event.h>
#include <events/press_event.h>
#include <events/release_event.h>
#include <events/cancel_event.h>
#include <events/long_press_event.h>
#include <events/drag_event.h>
#include <common/screen.h>
#include <common/task.h>
#include <common/task_manager.h>
#include <gfx_utils/graphic_log.h>
#include <gfx_utils/mem_api.h>
#if defined(GRAPHIC_ENABLE_COMPONENT_GRADIENT_FLAG) && GRAPHIC_ENABLE_COMPONENT_GRADIENT_FLAG
#include <gfx_utils/gradient_info.h>
#endif
#include <hal_tick.h>
#include <core/render_manager.h>
#include <dock/input_device.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <climits>
#include <new>
#include <unordered_map>

#include "securec.h"

/* Point injection is gated by an explicit, release-safe opt-in macro AND the
 * native EventInjector (which only exists under ENABLE_DEBUG). The headers are
 * pulled in only then, so the file compiles cleanly on release configs. */
#if defined(OH_UI_ENABLE_POINT_INJECTION) && (defined(ENABLE_DEBUG) && ENABLE_DEBUG)
#include "dfx/event_injector.h"
#include "gfx_utils/input_event_info.h"
#if ENABLE_WINDOW
#include "window/window.h"
#endif
#endif

/* ===========================================================================
 *  Native type guards. The wrapper never assumes RTTI; every static_cast is
 *  preceded by an explicit UIViewType check so a wrong-type handle is rejected
 *  before any virtual dispatch on the wrong class.
 *  ========================================================================= */

namespace {
/* Safe UIViewType read (mirrors SafeGetViewType in oh_ui_view_capi.cpp). */
OHOS::UIViewType NativeType(const OH_UI_ViewHandle *h)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(h);
    return (v != nullptr) ? v->GetViewType() : OHOS::UI_NUMBER_MAX;
}

OH_UI_ProgressDirection FromBoxDirection(OHOS::UIBoxProgress::Direction d)
{
    switch (d) {
        case OHOS::UIBoxProgress::Direction::DIR_LEFT_TO_RIGHT:
            return OH_UI_PROGRESS_DIR_LEFT_TO_RIGHT;
        case OHOS::UIBoxProgress::Direction::DIR_RIGHT_TO_LEFT:
            return OH_UI_PROGRESS_DIR_RIGHT_TO_LEFT;
        case OHOS::UIBoxProgress::Direction::DIR_TOP_TO_BOTTOM:
            return OH_UI_PROGRESS_DIR_TOP_TO_BOTTOM;
        case OHOS::UIBoxProgress::Direction::DIR_BOTTOM_TO_TOP:
        default:
            return OH_UI_PROGRESS_DIR_BOTTOM_TO_TOP;
    }
}

constexpr int16_t INT16_MAX_VAL = 32767;

/* Map OH_UI_DragDirection <-> native DragEvent direction codes (1:1). */
OH_UI_DragDirection ToDragDirection(uint8_t native)
{
    switch (native) {
        case OHOS::DragEvent::DIRECTION_LEFT_TO_RIGHT:
            return OH_UI_DRAG_DIR_LEFT_TO_RIGHT;
        case OHOS::DragEvent::DIRECTION_RIGHT_TO_LEFT:
            return OH_UI_DRAG_DIR_RIGHT_TO_LEFT;
        case OHOS::DragEvent::DIRECTION_TOP_TO_BOTTOM:
            return OH_UI_DRAG_DIR_TOP_TO_BOTTOM;
        case OHOS::DragEvent::DIRECTION_BOTTOM_TO_TOP:
        default:
            return OH_UI_DRAG_DIR_BOTTOM_TO_TOP;
    }
}

OHOS::UIBoxProgress::Direction ToBoxDirection(OH_UI_ProgressDirection d)
{
    switch (d) {
        case OH_UI_PROGRESS_DIR_LEFT_TO_RIGHT:
            return OHOS::UIBoxProgress::Direction::DIR_LEFT_TO_RIGHT;
        case OH_UI_PROGRESS_DIR_RIGHT_TO_LEFT:
            return OHOS::UIBoxProgress::Direction::DIR_RIGHT_TO_LEFT;
        case OH_UI_PROGRESS_DIR_TOP_TO_BOTTOM:
            return OHOS::UIBoxProgress::Direction::DIR_TOP_TO_BOTTOM;
        case OH_UI_PROGRESS_DIR_BOTTOM_TO_TOP:
        default:
            return OHOS::UIBoxProgress::Direction::DIR_BOTTOM_TO_TOP;
    }
}
} // namespace

/* ===========================================================================
 *  G-01 / G-04  Event listener adapters + composite EVENTS-slot state
 *
 *  The EVENTS slot holds at most one EventListenerState per view. It owns the
 *  touch / long-press / drag adapter objects and ALSO acts as the toggle
 *  OnChangeListener (multi-inheritance), so a single slot serves all four.
 *  Each adapter keeps a borrowed OH_UI_ViewHandle* (the public handle) so
 *  callbacks receive exactly the handle the application registered with.
 *  ========================================================================= */

namespace {

class CapiTouchAdapter : public OHOS::UIView::OnTouchListener {
public:
    CapiTouchAdapter(OH_UI_OnTouchCallback cb, OH_UI_ViewHandle *handle) : cb_(cb), handle_(handle) {}
    ~CapiTouchAdapter() override = default;

    bool OnPress(OHOS::UIView &view, const OHOS::PressEvent &event) override
    {
        return Dispatch(event, OH_UI_TOUCH_PHASE_PRESS);
    }
    bool OnRelease(OHOS::UIView &view, const OHOS::ReleaseEvent &event) override
    {
        return Dispatch(event, OH_UI_TOUCH_PHASE_RELEASE);
    }
    bool OnCancel(OHOS::UIView &view, const OHOS::CancelEvent &event) override
    {
        return Dispatch(event, OH_UI_TOUCH_PHASE_CANCEL);
    }

private:
    bool Dispatch(const OHOS::Event &event, OH_UI_TouchPhase phase)
    {
        if (cb_ != nullptr) {
            const OHOS::Point &pos = event.GetCurrentPos();
            /* Native Point fields are int16_t; widen to the public int32. */
            cb_(handle_, phase, static_cast<int32>(pos.x), static_cast<int32>(pos.y));
            return true;
        }
        return false;
    }
    OH_UI_OnTouchCallback cb_;
    OH_UI_ViewHandle *handle_;
};

class CapiLongPressAdapter : public OHOS::UIView::OnLongPressListener {
public:
    CapiLongPressAdapter(OH_UI_OnLongPressCallback cb, OH_UI_ViewHandle *handle) : cb_(cb), handle_(handle) {}
    ~CapiLongPressAdapter() override = default;

    bool OnLongPress(OHOS::UIView &view, const OHOS::LongPressEvent &event) override
    {
        if (cb_ != nullptr) {
            const OHOS::Point &pos = event.GetCurrentPos();
            cb_(handle_, static_cast<int32>(pos.x), static_cast<int32>(pos.y));
            return true;
        }
        return false;
    }

private:
    OH_UI_OnLongPressCallback cb_;
    OH_UI_ViewHandle *handle_;
};

class CapiDragAdapter : public OHOS::UIView::OnDragListener {
public:
    explicit CapiDragAdapter(OH_UI_ViewHandle *handle) : handle_(handle) {}
    ~CapiDragAdapter() override = default;

    void SetCallback(OH_UI_OnDragCallback cb) { cb_ = cb; }
    void SetCallbackEx(OH_UI_OnDragCallbackEx cb) { cbEx_ = cb; }
    bool HasCallbacks() const { return cb_ != nullptr || cbEx_ != nullptr; }

    bool OnDragStart(OHOS::UIView &view, const OHOS::DragEvent &event) override
    {
        return Dispatch(event, OH_UI_DRAG_PHASE_START);
    }
    bool OnDrag(OHOS::UIView &view, const OHOS::DragEvent &event) override
    {
        return Dispatch(event, OH_UI_DRAG_PHASE_DRAG);
    }
    bool OnDragEnd(OHOS::UIView &view, const OHOS::DragEvent &event) override
    {
        return Dispatch(event, OH_UI_DRAG_PHASE_END);
    }

private:
    bool Dispatch(const OHOS::DragEvent &event, OH_UI_DragPhase phase)
    {
        const OH_UI_DragEventInfo info = {
            phase, ToDragDirection(event.GetDragDirection()),
            event.GetCurrentPos().x, event.GetCurrentPos().y,
            event.GetStartPoint().x, event.GetStartPoint().y,
            event.GetLastPoint().x, event.GetLastPoint().y,
            event.GetPreLastPoint().x, event.GetPreLastPoint().y,
            event.GetDeltaX(), event.GetDeltaY()
        };
        const auto cb = cb_;
        const auto cbEx = cbEx_;
        if (cb != nullptr) {
            cb(handle_, info.phase, info.direction, info.dx, info.dy);
        }
        if (cbEx != nullptr && cbEx_ == cbEx) {
            cbEx(handle_, &info);
        }
        return HasCallbacks();
    }
    OH_UI_OnDragCallback cb_ = nullptr;
    OH_UI_OnDragCallbackEx cbEx_ = nullptr;
    OH_UI_ViewHandle *handle_;
};

/* Click listener: OH_UI_OnClickCallback(view) -- no coords/userData.
 * Lives in the EVENTS-slot composite state alongside touch/long-press/drag so
 * the touchable_ invariant (see RefreshTouchable) is evaluated uniformly. */
class CapiClickAdapter : public OHOS::UIView::OnClickListener {
public:
    CapiClickAdapter(OH_UI_OnClickCallback cb, OH_UI_ViewHandle *handle) : cb_(cb), handle_(handle) {}
    ~CapiClickAdapter() override = default;

    bool OnClick(OHOS::UIView &view, const OHOS::ClickEvent &event) override
    {
        if (cb_ != nullptr) {
            cb_(handle_);
            return true;
        }
        return false;
    }

private:
    OH_UI_OnClickCallback cb_;
    OH_UI_ViewHandle *handle_;
};

/*
 * Composite state for the EVENTS slot. Owns touch/long-press/drag/click adapters
 * and IS the toggle OnChangeListener (so programmatic SetState can suppress
 * the callback via the toggleSuppress_ flag).
 *
 * Reentrancy / lifecycle:
 *  - BeforeDelete() clears every native listener pointer BEFORE the native
 *    view is destroyed, so the framework teardown / a racing dispatch cannot
 *    reach a soon-to-be-deleted adapter.
 *  - The state object itself is destroyed AFTER the native view (View_Delete
 *    deletes states last), so the adapters it owns are freed when nothing can
 *    reference them.
 *  - toggleSuppress_ guards the synchronous OnChange fired by
 *    UICheckBox::SetState during programmatic OH_UI_Toggle_SetState.
 */
class EventListenerState : public OHOS::UiCapi::ViewState,
                          public OHOS::UICheckBox::OnChangeListener {
public:
    explicit EventListenerState(OH_UI_ViewHandle *handle) : handle_(handle)
    {
        view_ = OHOS::UiCapi::GetView(handle);
    }
    ~EventListenerState() override
    {
        delete touchAdapter_;
        delete longPressAdapter_;
        delete dragAdapter_;
        delete clickAdapter_;
        /* toggle listener is `this`; nothing extra to free. */
    }

    /* --- touch --- */
    OH_UI_ErrCode SetTouch(OH_UI_OnTouchCallback cb)
    {
        if (view_ == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        if (cb == nullptr) {
            view_->SetOnTouchListener(nullptr);
            delete touchAdapter_;
            touchAdapter_ = nullptr;
            RefreshTouchable();
            return OH_UI_ERR_OK;
        }
        auto *adapter = new (std::nothrow) CapiTouchAdapter(cb, handle_);
        if (adapter == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        /* Native SetOnTouchListener overwrites the prior pointer (does not
           delete it), so we swap-and-free to avoid leaking the old adapter. */
        view_->SetOnTouchListener(adapter);
        delete touchAdapter_;
        touchAdapter_ = adapter;
        RefreshTouchable();
        return OH_UI_ERR_OK;
    }

    /* --- long press --- */
    OH_UI_ErrCode SetLongPress(OH_UI_OnLongPressCallback cb)
    {
        if (view_ == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        if (cb == nullptr) {
            view_->SetOnLongPressListener(nullptr);
            delete longPressAdapter_;
            longPressAdapter_ = nullptr;
            RefreshTouchable();
            return OH_UI_ERR_OK;
        }
        auto *adapter = new (std::nothrow) CapiLongPressAdapter(cb, handle_);
        if (adapter == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        view_->SetOnLongPressListener(adapter);
        delete longPressAdapter_;
        longPressAdapter_ = adapter;
        RefreshTouchable();
        return OH_UI_ERR_OK;
    }

    /* --- drag --- */
    OH_UI_ErrCode SetDrag(OH_UI_OnDragCallback cb)
    {
        if (view_ == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        if (cb != nullptr && dragAdapter_ == nullptr) {
            dragAdapter_ = new (std::nothrow) CapiDragAdapter(handle_);
            if (dragAdapter_ == nullptr) {
                return OH_UI_ERR_NO_MEMORY;
            }
        }
        if (dragAdapter_ != nullptr) {
            dragAdapter_->SetCallback(cb);
            view_->SetOnDragListener(dragAdapter_->HasCallbacks() ? dragAdapter_ : nullptr);
        }
        RefreshTouchable();
        return OH_UI_ERR_OK;
    }

    OH_UI_ErrCode SetDragEx(OH_UI_OnDragCallbackEx cb)
    {
        if (view_ == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        if (cb != nullptr && dragAdapter_ == nullptr) {
            dragAdapter_ = new (std::nothrow) CapiDragAdapter(handle_);
            if (dragAdapter_ == nullptr) {
                return OH_UI_ERR_NO_MEMORY;
            }
        }
        if (dragAdapter_ != nullptr) {
            dragAdapter_->SetCallbackEx(cb);
            view_->SetOnDragListener(dragAdapter_->HasCallbacks() ? dragAdapter_ : nullptr);
        }
        RefreshTouchable();
        return OH_UI_ERR_OK;
    }

    /* --- click --- */
    OH_UI_ErrCode SetClick(OH_UI_OnClickCallback cb)
    {
        if (view_ == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        if (cb == nullptr) {
            view_->SetOnClickListener(nullptr);
            delete clickAdapter_;
            clickAdapter_ = nullptr;
            RefreshTouchable();
            return OH_UI_ERR_OK;
        }
        auto *adapter = new (std::nothrow) CapiClickAdapter(cb, handle_);
        if (adapter == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        /* Native SetOnClickListener overwrites the prior pointer (does not
           delete it), so swap-and-free to avoid leaking the old adapter. */
        view_->SetOnClickListener(adapter);
        delete clickAdapter_;
        clickAdapter_ = adapter;
        RefreshTouchable();
        return OH_UI_ERR_OK;
    }

    /*
     * touchable_ invariant: UIView defaults to touchable_=false and the
     * hit-test (UIView::GetTargetView) skips non-touchable views, so no
     * touch/long-press/drag/click callback can ever fire unless we opt in.
     * Keep touchable_ in sync with "any event adapter registered". Toggle is
     * exempt: UICheckBox/UIToggleButton set touchable_=true in their ctors. */
    void RefreshTouchable()
    {
        if (view_ == nullptr) {
            return;
        }
        view_->SetTouchable(touchAdapter_ != nullptr || longPressAdapter_ != nullptr ||
                            dragAdapter_ != nullptr || clickAdapter_ != nullptr);
    }

    /* --- toggle change (only valid when view is a toggle/checkbox) --- */
    OH_UI_ErrCode SetToggleChange(OH_UI_OnToggleChangeCallback cb)
    {
        if (view_ == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        if (NativeType(handle_) != OHOS::UI_TOGGLE_BUTTON) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        toggleCb_ = cb;
        /* Register `this` once; replacing toggleCb_ does not require
           re-registering (the native pointer stays valid for the view's
           lifetime because the state outlives the native view). */
        static_cast<OHOS::UICheckBox *>(view_)->SetOnChangeListener(cb != nullptr ? this : nullptr);
        return OH_UI_ERR_OK;
    }

    /* Suppress toggle OnChange during programmatic SetState. */
    void SetToggleSuppress(bool s) { toggleSuppress_ = s; }

    /* UICheckBox::OnChangeListener: fires on BOTH user click and programmatic
       SetState; toggleSuppress_ filters out the programmatic case. */
    bool OnChange(OHOS::UICheckBox::UICheckBoxState state) override
    {
        if (toggleSuppress_) {
            return true;
        }
        if (toggleCb_ != nullptr) {
            toggleCb_(handle_, state == OHOS::UICheckBox::SELECTED);
        }
        return true;
    }

    void BeforeDelete() override
    {
        /* Called by View_Delete BEFORE the native view is destroyed. Drop all
           native listener references so framework teardown cannot dispatch
           into a deleted adapter. The adapters themselves are freed in ~this.
           NOTE: use view_ directly (NOT NativeType(handle_)) — handle->deleting
           is already true here so GetView would return nullptr and the toggle
           type check would silently skip clearing the change listener. */
        if (view_ != nullptr) {
            view_->SetOnTouchListener(nullptr);
            view_->SetOnLongPressListener(nullptr);
            view_->SetOnDragListener(nullptr);
            view_->SetOnClickListener(nullptr);
            if (view_->GetViewType() == OHOS::UI_TOGGLE_BUTTON) {
                static_cast<OHOS::UICheckBox *>(view_)->SetOnChangeListener(nullptr);
            }
            view_ = nullptr;
        }
    }

private:
    OH_UI_ViewHandle *handle_;
    OHOS::UIView *view_;
    CapiTouchAdapter *touchAdapter_ = nullptr;
    CapiLongPressAdapter *longPressAdapter_ = nullptr;
    CapiDragAdapter *dragAdapter_ = nullptr;
    CapiClickAdapter *clickAdapter_ = nullptr;
    OH_UI_OnToggleChangeCallback toggleCb_ = nullptr;
    bool toggleSuppress_ = false;
};

/* Lazily create-or-fetch the EVENTS-slot state for a handle. */
EventListenerState *EventsState(OH_UI_ViewHandle *handle)
{
    if (OHOS::UiCapi::GetView(handle) == nullptr) {
        return nullptr;
    }
    auto *existing = static_cast<EventListenerState *>(OHOS::UiCapi::GetState(handle, OHOS::UiCapi::StateSlot::EVENTS));
    if (existing != nullptr) {
        return existing;
    }
    auto *st = new (std::nothrow) EventListenerState(handle);
    if (st == nullptr) {
        return nullptr;
    }
    if (!OHOS::UiCapi::SetState(handle, OHOS::UiCapi::StateSlot::EVENTS, st)) {
        /* Slot already occupied by a non-EventListenerState (should not happen:
           EVENTS slot is owned by this module) or handle became invalid. */
        delete st;
        return nullptr;
    }
    return st;
}
} // namespace

/* --- public G-01 entries --- */

OH_UI_ErrCode OH_UI_View_SetOnTouchListener(OH_UI_ViewHandle *view, OH_UI_OnTouchCallback cb)
{
    if (OHOS::UiCapi::GetView(view) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    EventListenerState *st = EventsState(view);
    if (st == nullptr) {
        return cb == nullptr ? OH_UI_ERR_OK : OH_UI_ERR_NO_MEMORY;
    }
    return st->SetTouch(cb);
}

OH_UI_ErrCode OH_UI_View_SetOnLongPressListener(OH_UI_ViewHandle *view, OH_UI_OnLongPressCallback cb)
{
    if (OHOS::UiCapi::GetView(view) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    EventListenerState *st = EventsState(view);
    if (st == nullptr) {
        return cb == nullptr ? OH_UI_ERR_OK : OH_UI_ERR_NO_MEMORY;
    }
    return st->SetLongPress(cb);
}

OH_UI_ErrCode OH_UI_View_SetOnDragListener(OH_UI_ViewHandle *view, OH_UI_OnDragCallback cb)
{
    if (OHOS::UiCapi::GetView(view) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    EventListenerState *st = EventsState(view);
    if (st == nullptr) {
        return cb == nullptr ? OH_UI_ERR_OK : OH_UI_ERR_NO_MEMORY;
    }
    return st->SetDrag(cb);
}

OH_UI_ErrCode OH_UI_View_SetOnDragListenerEx(OH_UI_ViewHandle *view, OH_UI_OnDragCallbackEx cb)
{
    if (OHOS::UiCapi::GetView(view) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    EventListenerState *state = EventsState(view);
    if (state == nullptr) {
        return cb == nullptr ? OH_UI_ERR_OK : OH_UI_ERR_NO_MEMORY;
    }
    return state->SetDragEx(cb);
}

OH_UI_ErrCode OH_UI_View_SetOnClick(OH_UI_ViewHandle *view, OH_UI_OnClickCallback cb)
{
    if (OHOS::UiCapi::GetView(view) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    EventListenerState *st = EventsState(view);
    if (st == nullptr) {
        return cb == nullptr ? OH_UI_ERR_OK : OH_UI_ERR_NO_MEMORY;
    }
    return st->SetClick(cb);
}

OH_UI_ErrCode OH_UI_View_SetDraggable(OH_UI_ViewHandle *view, boolean draggable)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(view);
    if (v == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    v->SetDraggable(draggable);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetDragParentInstead(OH_UI_ViewHandle *view, boolean dragParentInstead)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(view);
    if (v == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    v->SetDragParentInstead(dragParentInstead);
    return OH_UI_ERR_OK;
}

/* --- public G-04 entry --- */

OH_UI_ErrCode OH_UI_Toggle_SetOnChangeListener(OH_UI_ViewHandle *toggle, OH_UI_OnToggleChangeCallback cb)
{
    if (OHOS::UiCapi::GetView(toggle) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(toggle) != OHOS::UI_TOGGLE_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (cb == nullptr) {
        /* Unregister even if no EventListenerState was created yet (no-op). */
        auto *existing =
            static_cast<EventListenerState *>(OHOS::UiCapi::GetState(toggle, OHOS::UiCapi::StateSlot::EVENTS));
        if (existing != nullptr) {
            return existing->SetToggleChange(nullptr);
        }
        return OH_UI_ERR_OK;
    }
    EventListenerState *st = EventsState(toggle);
    if (st == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    return st->SetToggleChange(cb);
}

/* ===========================================================================
 *  G-04 helper: programmatic toggle SetState with callback suppression.
 *
 *  Forward-declared by oh_ui_view_capi.cpp (OH_UI_Toggle_SetState routes here
 *  so the listener does NOT fire for programmatic state changes). Declared
 *  with C++ linkage in namespace OHOS::UiCapi; the signature is intentionally
 *  plain (OH_UI_ErrCode out) so the forward declaration in the other TU needs
 *  no shared struct.
 *  ========================================================================= */
namespace OHOS {
namespace UiCapi {
OH_UI_ErrCode SetToggleStateSuppressed(OH_UI_ViewHandle *handle, boolean state);
void RecordEditTextInputType(OH_UI_ViewHandle *handle, OH_UI_InputType type);
} // namespace UiCapi
} // namespace OHOS

OH_UI_ErrCode OHOS::UiCapi::SetToggleStateSuppressed(OH_UI_ViewHandle *handle, boolean state)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(handle);
    if (v == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Guard the handle type before the static_cast (the original 6.0 setter did
       not check, so a wrong-type handle would silently UB). */
    if (v->GetViewType() != OHOS::UI_TOGGLE_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto *st = static_cast<EventListenerState *>(OHOS::UiCapi::GetState(handle, OHOS::UiCapi::StateSlot::EVENTS));
    if (st != nullptr) {
        st->SetToggleSuppress(true);
    }
    static_cast<OHOS::UIToggleButton *>(v)->SetState(state);
    if (st != nullptr) {
        st->SetToggleSuppress(false);
    }
    return OH_UI_ERR_OK;
}

/* ===========================================================================
 *  G-17 helper: record the application-set EditText input type so the getter
 *  can return NUMBER distinctly (native has no NUMBER type on this baseline).
 *  ========================================================================= */

namespace {
struct EditTextInputRecord {
    OH_UI_InputType type;
    bool set;
};
std::unordered_map<OHOS::UIView *, EditTextInputRecord> &EditTextInputMap()
{
    static std::unordered_map<OHOS::UIView *, EditTextInputRecord> map;
    return map;
}
} // namespace

void OHOS::UiCapi::RecordEditTextInputType(OH_UI_ViewHandle *handle, OH_UI_InputType type)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(handle);
    if (v == nullptr) {
        return;
    }
    EditTextInputMap()[v] = EditTextInputRecord{type, true};
}

/* ===========================================================================
 *  G-02  Global capabilities
 *  ========================================================================= */

OH_UI_ErrCode OH_UI_GetScreenSize(int32 *width, int32 *height)
{
    if (width == nullptr || height == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Screen &screen = OHOS::Screen::GetInstance();
    *width = static_cast<int32>(screen.GetWidth());
    *height = static_cast<int32>(screen.GetHeight());
    return OH_UI_ERR_OK;
}

namespace {
constexpr uint32_t FPS_LOG_INTERVAL_MS = 1000;
constexpr int FPS_DECIMAL_SCALE = 100;
class CapiFPSLogTask final : public OHOS::Task {
public:
    CapiFPSLogTask() : OHOS::Task(FPS_LOG_INTERVAL_MS) {}
    void Callback() override
    {
        const float fps = OHOS::RenderManager::GetInstance().GetFPS();
        GRAPHIC_LOGI("[OH_UI] render FPS: %d.%02d", static_cast<int>(fps),
                     static_cast<int>(fps * FPS_DECIMAL_SCALE) % FPS_DECIMAL_SCALE);
        (void)fps;
    }
};
}

void OH_UI_EnableFPSLog(boolean enable)
{
    static CapiFPSLogTask task;
    static bool registered = false;
    if (enable && !registered) {
        OHOS::TaskManager::GetInstance()->Add(&task);
        registered = true;
    } else if (!enable && registered) {
        OHOS::TaskManager::GetInstance()->Remove(&task);
        registered = false;
    }
}

/* --- Point injection (G-02) --- */

OH_UI_ErrCode OH_UI_InjectPointEvent(const OH_UI_PointData *points, uint16 count)
{
    if (points == nullptr || count == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    for (uint16 i = 0; i < count; ++i) {
        const OH_UI_PointData &sample = points[i];
        if (sample.x < INT16_MIN || sample.x > INT16_MAX || sample.y < INT16_MIN || sample.y > INT16_MAX ||
            (sample.state != OHOS::InputDevice::STATE_PRESS && sample.state != OHOS::InputDevice::STATE_RELEASE)) {
            return OH_UI_ERR_INVALID_PARAM;
        }
    }
#if defined(OH_UI_ENABLE_POINT_INJECTION) && (defined(ENABLE_DEBUG) && ENABLE_DEBUG)
    /* Dispatch through the real native hit-test path:
       EventInjector -> PointEventInjector -> InputDevice -> RootView.
       OH_UI_ENABLE_POINT_INJECTION is the explicit, release-safe opt-in; the
       native EventInjector class only exists under ENABLE_DEBUG, so both must
       be on for the body to compile. */
#if ENABLE_WINDOW
    OHOS::Window *window = OHOS::RootView::GetInstance()->GetBoundWindow();
    if (window == nullptr) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    if (window->GetWindowId() < 0) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
#endif
    OHOS::EventInjector *injector = OHOS::EventInjector::GetInstance();
    if (injector == nullptr) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    if (!injector->IsEventInjectorRegistered(OHOS::EventDataType::POINT_TYPE) &&
        !injector->RegisterEventInjector(OHOS::EventDataType::POINT_TYPE)) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    OHOS::DeviceData *data = new (std::nothrow) OHOS::DeviceData[count]();
    if (data == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    for (uint16 i = 0; i < count; i++) {
        data[i].point = OHOS::Point{static_cast<int16_t>(points[i].x), static_cast<int16_t>(points[i].y)};
        data[i].state = static_cast<uint16_t>(points[i].state);
    }
    bool ok = injector->SetInjectEvent(data, count, OHOS::EventDataType::POINT_TYPE);
    delete[] data;
    return ok ? OH_UI_ERR_OK : OH_UI_ERR_INVALID_PARAM;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

/* ===========================================================================
 *  G-03  Align in parent (one-shot geometry)
 *  ========================================================================= */

static int32 AlignHorizontal(OH_UI_AlignInParent align, int32 parentX, int32 parentW, int32 width)
{
    constexpr int32 centerDivisor = 2;
    switch (align) {
        case OH_UI_ALIGN_IN_PARENT_TOP_START:
        case OH_UI_ALIGN_IN_PARENT_CENTER_START:
        case OH_UI_ALIGN_IN_PARENT_BOTTOM_START:
            return parentX;
        case OH_UI_ALIGN_IN_PARENT_TOP_CENTER:
        case OH_UI_ALIGN_IN_PARENT_CENTER:
        case OH_UI_ALIGN_IN_PARENT_BOTTOM_CENTER:
            return parentX + (parentW - width) / centerDivisor;
        default:
            return parentX + parentW - width;
    }
}

static int32 AlignVertical(OH_UI_AlignInParent align, int32 parentY, int32 parentH, int32 height)
{
    constexpr int32 centerDivisor = 2;
    switch (align) {
        case OH_UI_ALIGN_IN_PARENT_TOP_START:
        case OH_UI_ALIGN_IN_PARENT_TOP_CENTER:
        case OH_UI_ALIGN_IN_PARENT_TOP_END:
            return parentY;
        case OH_UI_ALIGN_IN_PARENT_CENTER_START:
        case OH_UI_ALIGN_IN_PARENT_CENTER:
        case OH_UI_ALIGN_IN_PARENT_CENTER_END:
            return parentY + (parentH - height) / centerDivisor;
        default:
            return parentY + parentH - height;
    }
}

OH_UI_ErrCode OH_UI_View_SetAlignInParent(OH_UI_ViewHandle *view, OH_UI_AlignInParent align)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(view);
    if (v == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (align < OH_UI_ALIGN_IN_PARENT_TOP_START || align > OH_UI_ALIGN_IN_PARENT_BOTTOM_END) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *parent = v->GetParent();
    if (parent == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* RootView has no parent already (rejected above). Guard against the root
       singleton being passed as @p view by type as well. */
    if (NativeType(view) == OHOS::UI_ROOT_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Compute against the parent's CONTENT rect (excludes parent border/
       padding), then the view's own width/height. This is a one-shot position
       set; subsequent parent/child size changes do NOT re-flow. */
    OHOS::Rect content = parent->GetContentRect();
    int32 parentX = content.GetX();
    int32 parentY = content.GetY();
    int32 parentW = content.GetWidth();
    int32 parentH = content.GetHeight();
    int32 vw = static_cast<int32>(v->GetWidth());
    int32 vh = static_cast<int32>(v->GetHeight());

    int32 x = AlignHorizontal(align, parentX, parentW, vw);
    int32 y = AlignVertical(align, parentY, parentH, vh);
    /* SetPosition takes int16_t; reject out-of-range to avoid silent
       truncation (consistent with CircleProgress_SetCenterPosition). */
    if (x < INT16_MIN || x > INT16_MAX_VAL || y < INT16_MIN || y > INT16_MAX_VAL) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    v->SetPosition(static_cast<int16_t>(x), static_cast<int16_t>(y));
    v->Invalidate();
    return OH_UI_ERR_OK;
}

/* ===========================================================================
 *  G-05  Progress step / direction
 *  ========================================================================= */

static bool IsProgress(const OH_UI_ViewHandle *h)
{
    OHOS::UIViewType t = NativeType(h);
    return t == OHOS::UI_BOX_PROGRESS || t == OHOS::UI_CIRCLE_PROGRESS;
}

OH_UI_ErrCode OH_UI_Progress_SetStep(OH_UI_ViewHandle *progress, uint32 step)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(progress);
    if (v == nullptr || !IsProgress(progress) || step == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIAbstractProgress *p = static_cast<OHOS::UIAbstractProgress *>(v);
    p->SetStep(step);
    /* Immediately re-quantize the current displayed value down to the new
       step boundary so the visual snaps without waiting for the next
       SetValue. We read curValue via GetValue (the raw clamped value) and
       re-issue a quantized SetValue. */
    int32_t cur = p->GetValue();
    int32_t rangeMin = p->GetRangeMin();
    int32_t quantized = cur;
    if (step > 1) {
        int32_t rel = cur - rangeMin;
        int32_t q = (rel >= 0) ? (rel / static_cast<int32_t>(step)) * static_cast<int32_t>(step)
                               : -((-rel) / static_cast<int32_t>(step)) * static_cast<int32_t>(step);
        quantized = rangeMin + q;
    }
    if (quantized != cur) {
        p->SetValue(quantized);
    }
    p->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Progress_SetDirection(OH_UI_ViewHandle *progress, OH_UI_ProgressDirection direction)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(progress);
    if (v == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(progress) != OHOS::UI_BOX_PROGRESS) {
        /* CircleProgress has no direction: reject, do not silently succeed. */
        return (NativeType(progress) == OHOS::UI_CIRCLE_PROGRESS) ? OH_UI_ERR_NOT_SUPPORTED
                                                                  : OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIBoxProgress *>(v)->SetDirection(ToBoxDirection(direction));
    v->Invalidate();
    return OH_UI_ERR_OK;
}

/* ===========================================================================
 *  G-17  Single-point supplements
 *  ========================================================================= */

OH_UI_ErrCode OH_UI_TimePicker_GetSelected(OH_UI_ViewHandle *timePicker, char *buf, uint32 bufLen, uint32 *outLen)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(timePicker);
    if (v == nullptr || NativeType(timePicker) != OHOS::UI_TIME_PICKER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    const char *src = static_cast<OHOS::UITimePicker *>(v)->GetSelectValue();
    if (src == nullptr) {
        src = "";
    }
    /* Length definition INCLUDES the NUL terminator (per requirement). */
    uint32 need = static_cast<uint32>(std::strlen(src)) + 1;
    if (outLen != nullptr) {
        *outLen = need;
    }
    if (buf != nullptr) {
        if (bufLen < need) {
            /* Insufficient: do NOT partially write / NUL-terminate into the
               caller's buffer (avoid a misleading truncated value). */
            return OH_UI_ERR_INVALID_PARAM;
        }
        if (memcpy_s(buf, bufLen, src, need) != EOK) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        buf[need - 1] = '\0';
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_EditText_GetInputType(OH_UI_ViewHandle *editText, OH_UI_InputType *type)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(editText);
    if (v == nullptr || type == nullptr || NativeType(editText) != OHOS::UI_EDIT_TEXT) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Prefer the wrapper-side record so NUMBER reads back as NUMBER
       (distinguishable from NORMAL). Fall back to the native value when no
       record exists (e.g. the app never called SetInputType). */
    auto &map = EditTextInputMap();
    auto it = map.find(v);
    if (it != map.end() && it->second.set) {
        *type = it->second.type;
        return OH_UI_ERR_OK;
    }
    OHOS::InputType native = static_cast<OHOS::UIEditText *>(v)->GetInputType();
    switch (native) {
        case OHOS::InputType::PASSWORD_TYPE:
            *type = OH_UI_INPUT_TYPE_PASSWORD;
            break;
        case OHOS::InputType::TEXT_TYPE:
        default:
            *type = OH_UI_INPUT_TYPE_NORMAL;
            break;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_TextureMapper_SetSource(OH_UI_ViewHandle *mapper, const char *path)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(mapper);
    if (v == nullptr || path == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(mapper) != OHOS::UI_TEXTURE_MAPPER) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* UITextureMapper : UIImageView, SetSrc is inherited. Create(void) is
       preserved for compatibility; this supplies the texture post-create. */
    static_cast<OHOS::UITextureMapper *>(v)->SetSrc(path);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetBorderRadius(OH_UI_ViewHandle *view, int32 radius)
{
    if (OHOS::UiCapi::GetView(view) == nullptr || radius < 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_View_SetStyleEx(view, OH_UI_STYLE_BORDER_RADIUS, static_cast<int64>(radius));
}

OH_UI_ErrCode OH_UI_View_SetBorderWidth(OH_UI_ViewHandle *view, int32 width)
{
    if (OHOS::UiCapi::GetView(view) == nullptr || width < 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_View_SetStyleEx(view, OH_UI_STYLE_BORDER_WIDTH, static_cast<int64>(width));
}

/* ===========================================================================
 *  G-17  One-shot move / resize animation (ANIMATION slot)
 *
 *  The ANIMATION slot holds at most one OneShotAnimState per view. It owns the
 *  current OHOS::Animator and is itself the AnimatorCallback. Re-triggering
 *  MoveTo/ResizeTo cancels (does NOT complete) any in-flight animator first,
 *  then starts a fresh one — safe because the cancel happens in user call
 *  context, never inside an animation-iteration callback.
 *
 *  Safety contract:
 *   - "delete target before animation ends": View_Delete calls BeforeDelete()
 *     on the state BEFORE the native view is destroyed; BeforeDelete() stops
 *     the animator (suppressing its OnStop so it never touches the soon-dead
 *     view) and deletes it. The state destructor then runs AFTER the native
 *     view is gone and only deletes the animator if BeforeDelete did not
 *     (defensive), using `delete` directly (Animator::~Animator removes itself
 *     from the manager without invoking OnStop — no dead-view access).
 *   - "do not delete self inside the animation callback": OnStop() only snaps
 *     to the final value and marks the animator finished; it never deletes the
 *     animator or the state. The finished animator is freed on the NEXT
 *     MoveTo/ResizeTo call or at view deletion.
 *  ========================================================================= */

namespace {
class OneShotAnimState : public OHOS::UiCapi::ViewState,
                         public OHOS::AnimatorCallback {
public:
    explicit OneShotAnimState(OH_UI_ViewHandle *handle) : handle_(handle) {}

    ~OneShotAnimState() override
    {
        /* Defensive: if BeforeDelete did not run (it always does in
           View_Delete), free the animator without invoking OnStop (the native
           view is already gone by now). Animator::~Animator only removes
           itself from the AnimatorManager. */
        delete animator_;
        animator_ = nullptr;
    }

    OH_UI_ErrCode StartMoveTo(int32 x, int32 y, uint32 ms)
    {
        OHOS::UIView *v = OHOS::UiCapi::GetView(handle_);
        if (v == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        view_ = v;
        /* Cancel any in-flight one-shot (move or resize) without firing its
           completion (suppress OnStop so the view does not jump to the old
           target). Safe: we are in a user call, not a callback. */
        CancelInFlight();
        kind_ = KIND_MOVE;
        endX_ = x;
        endY_ = y;
        startX_ = static_cast<int32>(v->GetX());
        startY_ = static_cast<int32>(v->GetY());
        if (ms == 0) {
            /* Snap immediately, no animator. */
            if (!ClampAndSetPosition(v, x, y)) {
                return OH_UI_ERR_INVALID_PARAM;
            }
            kind_ = KIND_NONE;
            return OH_UI_ERR_OK;
        }
        return SpawnAnimator(v, ms);
    }

    OH_UI_ErrCode StartResizeTo(int32 w, int32 h, uint32 ms)
    {
        OHOS::UIView *v = OHOS::UiCapi::GetView(handle_);
        if (v == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        view_ = v;
        CancelInFlight();
        kind_ = KIND_RESIZE;
        endW_ = w;
        endH_ = h;
        startW_ = static_cast<int32>(v->GetWidth());
        startH_ = static_cast<int32>(v->GetHeight());
        if (ms == 0) {
            if (!ClampAndSetSize(v, w, h)) {
                return OH_UI_ERR_INVALID_PARAM;
            }
            kind_ = KIND_NONE;
            return OH_UI_ERR_OK;
        }
        return SpawnAnimator(v, ms);
    }

    /* Per-frame interpolation (AnimatorCallback). */
    void Callback(OHOS::UIView *v) override
    {
        if (animator_ == nullptr || v == nullptr) {
            return;
        }
        uint32_t period = animator_->GetTime();
        uint32_t run = animator_->GetRunTime();
        float t = (period == 0) ? 1.0f : static_cast<float>(run) / static_cast<float>(period);
        if (t < 0.0f) {
            t = 0.0f;
        }
        if (t > 1.0f) {
            t = 1.0f;
        }
        if (kind_ == KIND_MOVE) {
            int32 x = startX_ + static_cast<int32>((endX_ - startX_) * t);
            int32 y = startY_ + static_cast<int32>((endY_ - startY_) * t);
            ClampAndSetPosition(v, x, y);
        } else if (kind_ == KIND_RESIZE) {
            int32 w = startW_ + static_cast<int32>((endW_ - startW_) * t);
            int32 h = startH_ + static_cast<int32>((endH_ - startH_) * t);
            ClampAndSetSize(v, w, h);
        }
    }

    /* Natural completion: snap to final value. Never deletes anything. */
    void OnStop(OHOS::UIView &v) override
    {
        if (cancelling_) {
            return;
        }
        if (kind_ == KIND_MOVE) {
            ClampAndSetPosition(&v, endX_, endY_);
        } else if (kind_ == KIND_RESIZE) {
            ClampAndSetSize(&v, endW_, endH_);
        }
        /* The animator is now finished; leave it in place to be freed on the
           next Start*() call or at view deletion (see class doc). */
    }

    void BeforeDelete() override
    {
        /* View is about to be destroyed: cancel + free the animator now, while
           the view is still alive (so Stop is safe) and suppress OnStop. */
        CancelInFlight();
    }

private:
    enum Kind { KIND_NONE, KIND_MOVE, KIND_RESIZE };

    /* Stop and delete the current animator WITHOUT firing its completion. */
    void CancelInFlight()
    {
        if (animator_ != nullptr) {
            cancelling_ = true;
            animator_->Stop(); /* may invoke OnStop (suppressed by cancelling_) */
            cancelling_ = false;
            delete animator_;
            animator_ = nullptr;
        }
    }

    OH_UI_ErrCode SpawnAnimator(OHOS::UIView *v, uint32 ms)
    {
        animator_ = new (std::nothrow) OHOS::Animator(this, v, ms, false /* no repeat */);
        if (animator_ == nullptr) {
            kind_ = KIND_NONE;
            return OH_UI_ERR_NO_MEMORY;
        }
        animator_->Start();
        return OH_UI_ERR_OK;
    }

    static bool ClampAndSetPosition(OHOS::UIView *v, int32 x, int32 y)
    {
        if (x < INT16_MIN || x > INT16_MAX_VAL || y < INT16_MIN || y > INT16_MAX_VAL) {
            return false;
        }
        v->SetPosition(static_cast<int16_t>(x), static_cast<int16_t>(y));
        return true;
    }

    static bool ClampAndSetSize(OHOS::UIView *v, int32 w, int32 h)
    {
        if (w < 0 || w > INT16_MAX_VAL || h < 0 || h > INT16_MAX_VAL) {
            return false;
        }
        v->SetWidth(static_cast<int16_t>(w));
        v->SetHeight(static_cast<int16_t>(h));
        return true;
    }

    OH_UI_ViewHandle *handle_;
    OHOS::UIView *view_ = nullptr;
    OHOS::Animator *animator_ = nullptr;
    Kind kind_ = KIND_NONE;
    int32 startX_ = 0;
    int32 startY_ = 0;
    int32 endX_ = 0;
    int32 endY_ = 0;
    int32 startW_ = 0;
    int32 startH_ = 0;
    int32 endW_ = 0;
    int32 endH_ = 0;
    bool cancelling_ = false; /* suppresses OnStop during cancel/replacement */
};

OneShotAnimState *AnimState(OH_UI_ViewHandle *handle)
{
    if (OHOS::UiCapi::GetView(handle) == nullptr) {
        return nullptr;
    }
    auto *existing =
        static_cast<OneShotAnimState *>(OHOS::UiCapi::GetState(handle, OHOS::UiCapi::StateSlot::ANIMATION));
    if (existing != nullptr) {
        return existing;
    }
    auto *st = new (std::nothrow) OneShotAnimState(handle);
    if (st == nullptr) {
        return nullptr;
    }
    if (!OHOS::UiCapi::SetState(handle, OHOS::UiCapi::StateSlot::ANIMATION, st)) {
        delete st;
        return nullptr;
    }
    return st;
}
} // namespace

OH_UI_ErrCode OH_UI_Animator_MoveTo(OH_UI_ViewHandle *view, int32 x, int32 y, uint32 ms)
{
    if (OHOS::UiCapi::GetView(view) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OneShotAnimState *st = AnimState(view);
    if (st == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    return st->StartMoveTo(x, y, ms);
}

OH_UI_ErrCode OH_UI_Animator_ResizeTo(OH_UI_ViewHandle *view, int32 w, int32 h, uint32 ms)
{
    if (OHOS::UiCapi::GetView(view) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OneShotAnimState *st = AnimState(view);
    if (st == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    return st->StartResizeTo(w, h, ms);
}

struct OH_UI_ScreenBitmap {
    OHOS::ImageInfo info {};
};

OH_UI_ErrCode OH_UI_Screen_GetShape(OH_UI_ScreenShape *shape)
{
    if (shape == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *shape = OHOS::Screen::GetInstance().GetScreenShape() == OHOS::CIRCLE ?
        OH_UI_SCREEN_CIRCLE : OH_UI_SCREEN_RECTANGLE;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Screen_Capture(OH_UI_ScreenBitmap **bitmap)
{
    if (bitmap == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *bitmap = nullptr;
    auto *capture = new (std::nothrow) OH_UI_ScreenBitmap();
    if (capture == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    if (!OHOS::Screen::GetInstance().GetCurrentScreenBitmap(capture->info) || capture->info.data == nullptr) {
        OH_UI_Screen_FreeBitmap(capture);
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    *bitmap = capture;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ScreenBitmap_GetData(const OH_UI_ScreenBitmap *bitmap, OH_UI_ImageHeader *header,
                                         const uint8 **pixels, uint32 *size)
{
    if (bitmap == nullptr || header == nullptr || pixels == nullptr || size == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    const auto &info = bitmap->info;
    if (info.header.colorMode > OHOS::ARGB4444) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    *header = {info.header.width, info.header.height, static_cast<OH_UI_PixelFormat>(info.header.colorMode)};
    *pixels = info.data;
    *size = info.dataSize;
    return OH_UI_ERR_OK;
}

void OH_UI_Screen_FreeBitmap(OH_UI_ScreenBitmap *bitmap)
{
    if (bitmap != nullptr) {
        if (bitmap->info.data != nullptr) {
            OHOS::ImageCacheFree(bitmap->info);
        }
        delete bitmap;
    }
}

struct OH_UI_Timer {
    uint32_t period;
    uint32_t lastRun;
    OH_UI_TimerCallback callback;
    void *userData;
    OH_UI_Timer *next;
    bool cancelled;
};

namespace {
// A single native task avoids changing TaskManager's iterator during callbacks.
class TimerDispatcher final : public OHOS::Task {
public:
    TimerDispatcher() : Task(0)
    {
        Init();
    }

    void Add(OH_UI_Timer *timer)
    {
        timer->next = timers_;
        timers_ = timer;
    }

    void Remove(OH_UI_Timer *timer)
    {
        timer->cancelled = true;
        if (!dispatching_) {
            CollectCancelled();
        }
    }

    void Callback() override
    {
        dispatching_ = true;
        const uint32_t now = OHOS::HALTick::GetInstance().GetTime();
        for (auto *timer = timers_; timer != nullptr; timer = timer->next) {
            if (!timer->cancelled && now - timer->lastRun >= timer->period) {
                timer->lastRun = now;
                timer->callback(timer, timer->userData);
            }
        }
        dispatching_ = false;
        CollectCancelled();
    }

private:
    void CollectCancelled()
    {
        auto **link = &timers_;
        while (*link != nullptr) {
            auto *timer = *link;
            if (timer->cancelled) {
                *link = timer->next;
                delete timer;
            } else {
                link = &timer->next;
            }
        }
    }

    OH_UI_Timer *timers_ = nullptr;
    bool dispatching_ = false;
};

TimerDispatcher &GetTimerDispatcher()
{
    static TimerDispatcher dispatcher;
    return dispatcher;
}
}

OH_UI_Timer *OH_UI_Timer_Create(uint32 periodMs, OH_UI_TimerCallback callback, void *userData)
{
    if (periodMs == 0 || callback == nullptr) {
        return nullptr;
    }
    auto *timer = new (std::nothrow) OH_UI_Timer {
        periodMs, OHOS::HALTick::GetInstance().GetTime(), callback, userData, nullptr, false
    };
    if (timer != nullptr) {
        GetTimerDispatcher().Add(timer);
    }
    return timer;
}

void OH_UI_Timer_Delete(OH_UI_Timer *timer)
{
    if (timer != nullptr) {
        GetTimerDispatcher().Remove(timer);
    }
}

OH_UI_ErrCode OH_UI_Slider_SetDirection(OH_UI_ViewHandle *slider, OH_UI_ProgressDirection direction)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(slider);
    if (v == nullptr || NativeType(slider) != OHOS::UI_SLIDER ||
        direction < OH_UI_PROGRESS_DIR_LEFT_TO_RIGHT || direction > OH_UI_PROGRESS_DIR_BOTTOM_TO_TOP) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    static_cast<OHOS::UIBoxProgress *>(v)->SetDirection(ToBoxDirection(direction));
    v->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Slider_GetDirection(OH_UI_ViewHandle *slider, OH_UI_ProgressDirection *direction)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(slider);
    if (v == nullptr || NativeType(slider) != OHOS::UI_SLIDER || direction == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *direction = FromBoxDirection(static_cast<OHOS::UIBoxProgress *>(v)->GetDirection());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_Rotate(OH_UI_ViewHandle *view, int16 angle, float pivotX, float pivotY)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr || !std::isfinite(pivotX) || !std::isfinite(pivotY)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->Rotate(angle, OHOS::Vector2<float>(pivotX, pivotY));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_Scale(OH_UI_ViewHandle *view, float scaleX, float scaleY, float pivotX, float pivotY)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr || !std::isfinite(scaleX) || !std::isfinite(scaleY) ||
        !std::isfinite(pivotX) || !std::isfinite(pivotY) || scaleX == 0.0f || scaleY == 0.0f) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->Scale(OHOS::Vector2<float>(scaleX, scaleY), OHOS::Vector2<float>(pivotX, pivotY));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_Translate(OH_UI_ViewHandle *view, int16 x, int16 y)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->Translate(OHOS::Vector2<int16_t>(x, y));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_ResetTransform(OH_UI_ViewHandle *view)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->ResetTransParameter();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetOpacity(OH_UI_ViewHandle *view, uint8 opacity)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->SetOpaScale(opacity);
    native->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetZIndex(OH_UI_ViewHandle *view, int16 index)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->SetZIndex(index);
    native->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetCameraDistance(OH_UI_ViewHandle *view, int16 distance)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr || distance <= 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->SetCameraDistance(distance);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetWidthPercent(OH_UI_ViewHandle *view, float ratio)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr || !(ratio > 0.0f && ratio < 1.0f) ||
        native->GetParent() == nullptr || native->GetParent()->GetWidth() <= 1) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->SetWidthPercent(ratio);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetHeightPercent(OH_UI_ViewHandle *view, float ratio)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr || !(ratio > 0.0f && ratio < 1.0f) ||
        native->GetParent() == nullptr || native->GetParent()->GetHeight() <= 1) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->SetHeightPercent(ratio);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetXPercent(OH_UI_ViewHandle *view, float ratio)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr || !(ratio > 0.0f && ratio < 1.0f) ||
        native->GetParent() == nullptr || native->GetParent()->GetWidth() <= 1) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->SetXPercent(ratio);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetYPercent(OH_UI_ViewHandle *view, float ratio)
{
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr || !(ratio > 0.0f && ratio < 1.0f) ||
        native->GetParent() == nullptr || native->GetParent()->GetHeight() <= 1) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    native->SetYPercent(ratio);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetTransformMatrix(OH_UI_ViewHandle *view, const float *matrix, uint32 count)
{
    constexpr uint32 elementCount = 16;
    auto *native = OHOS::UiCapi::GetView(view);
    if (native == nullptr || matrix == nullptr || count != elementCount) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    for (uint32 i = 0; i < count; ++i) {
        if (!std::isfinite(matrix[i])) {
            return OH_UI_ERR_INVALID_PARAM;
        }
    }
    OHOS::TransformMap map(native->GetOrigRect());
    // The public 4x4 array is column-major; Matrix4 takes row-major arguments.
    constexpr uint32 MATRIX_DIMENSION = 4;
    constexpr uint32 secondColumn = 2;
    constexpr uint32 lastColumn = 3;
    map.SetMatrix(OHOS::Matrix4<float>(matrix[0], matrix[MATRIX_DIMENSION], matrix[secondColumn * MATRIX_DIMENSION],
        matrix[lastColumn * MATRIX_DIMENSION], matrix[1], matrix[MATRIX_DIMENSION + 1],
        matrix[secondColumn * MATRIX_DIMENSION + 1], matrix[lastColumn * MATRIX_DIMENSION + 1], matrix[secondColumn],
        matrix[MATRIX_DIMENSION + secondColumn], matrix[secondColumn * MATRIX_DIMENSION + secondColumn],
        matrix[lastColumn * MATRIX_DIMENSION + secondColumn], matrix[lastColumn],
        matrix[MATRIX_DIMENSION + lastColumn], matrix[secondColumn * MATRIX_DIMENSION + lastColumn],
        matrix[lastColumn * MATRIX_DIMENSION + lastColumn]));
    native->SetTransformMap(map);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_View_SetLinearGradient(OH_UI_ViewHandle *view, float angle, const OH_UI_GradientStop *stops,
    uint32 count)
{
    auto *native = OHOS::UiCapi::GetView(view);
    constexpr uint32 minStops = 2;
    constexpr uint32 maxStops = 16;
    const bool clear = stops == nullptr && count == 0;
    if (native == nullptr || (!clear && (stops == nullptr || count < minStops || count > maxStops ||
        !std::isfinite(angle)))) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#if defined(GRAPHIC_ENABLE_COMPONENT_GRADIENT_FLAG) && GRAPHIC_ENABLE_COMPONENT_GRADIENT_FLAG
    if (clear) {
        native->SetGradientInfo(nullptr);
        return OH_UI_ERR_OK;
    }
    static_assert(maxStops <= OHOS::LINEAR_GRADIENT_MAX_COLORS, "Gradient stops exceed the renderer limit");
    OHOS::GradientColorStop data[maxStops];
    float previous = 0.0f;
    for (uint32 i = 0; i < count; ++i) {
        const float offset = stops[i].offset;
        if (!std::isfinite(offset) || offset < previous || offset > 1.0f) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        previous = offset;
        const uint32 color = stops[i].color;
        constexpr uint32 CHANNEL_BITS = 8;
        constexpr uint32 redChannel = 2;
        constexpr uint32 alphaChannel = 3;
        data[i] = OHOS::GradientColorStop(static_cast<uint8_t>(color >> (redChannel * CHANNEL_BITS)),
            static_cast<uint8_t>(color >> CHANNEL_BITS), static_cast<uint8_t>(color),
            static_cast<uint8_t>(color >> (alphaChannel * CHANNEL_BITS)), offset);
    }
    auto *gradient = new (std::nothrow) OHOS::GradientInfo();
    if (gradient == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    gradient->direction = OHOS::CssGradientDirection::CUSTOM_ANGLE;
    gradient->angle = angle;
    gradient->SetColorStops(data, static_cast<uint8_t>(count));
    if (!gradient->isValid) {
        delete gradient;
        return OH_UI_ERR_NO_MEMORY;
    }
    native->SetGradientInfo(gradient);
    return OH_UI_ERR_OK;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}
