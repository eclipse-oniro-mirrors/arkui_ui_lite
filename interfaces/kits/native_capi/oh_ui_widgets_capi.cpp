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

/*
 * Widget-extension C API wrappers for G-06..G-11 and G-16.
 *
 * This translation unit implements the widget-family C API (Radio, Tabs,
 * Spannable, ImageAnimator, Qrcode, AnalogClock, DigitalClock, Chart) on
 * top of the ui_lite native C++ classes, using the shared private helpers
 * from oh_ui_capi_internal.h (GetView / AdoptView / GetState / SetState).
 *
 * All per-handle auxiliary data lives in WIDGET-slot ViewState subclasses.
 * The main wrapper's OH_UI_View_Delete calls BeforeDelete() (before native
 * view deletion) and then deletes the state (after native view deletion),
 * so resource release is split accordingly.
 */

#include "oh_ui_capi_internal.h"

#include <cmath>

#include <components/ui_view.h>
#include <components/ui_view_group.h>
#include <components/ui_label.h>
#include <components/ui_checkbox.h>
#include <components/ui_radio_button.h>
#include <components/ui_swipe_view.h>
#include <components/ui_image_animator.h>
#include <components/ui_qrcode.h>
#include <components/ui_abstract_clock.h>
#include <components/ui_analog_clock.h>
#include <components/ui_digital_clock.h>
#include <components/ui_chart.h>
#include <components/ui_axis.h>
#include <components/ui_image_view.h>
#include <layout/flex_layout.h>
#include <animator/animator.h>
#include <common/image.h>
#include <common/spannable_string.h>
#include <gfx_utils/color.h>
#include <gfx_utils/graphic_types.h>
#include <gfx_utils/style.h>
#include <font/ui_font_header.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <new>
#include <vector>

#include "securec.h"

#include "oh_ui_radio.h"
#include "oh_ui_tabs.h"
#include "oh_ui_spannable.h"
#include "oh_ui_image_animator.h"
#include "oh_ui_qrcode.h"
#include "oh_ui_analog_clock.h"
#include "oh_ui_digital_clock.h"
#include "oh_ui_chart.h"

/* ===== Opaque Spannable handle definition ===== */

struct OH_UI_Spannable {
    OH_UI_Spannable *liveNext = nullptr;
    OHOS::SpannableString *spannable = nullptr;
    char *textCopy = nullptr;  /* owned deep copy of the UTF-8 text */
    bool valid = true;         /* poisoned to false after Delete */
};

/* ===== Anonymous-namespace helpers and state classes ===== */

namespace {

bool FitsInt16(int32 value)
{
    return value >= INT16_MIN && value <= INT16_MAX;
}

/* Widget-state kind tag (no RTTI). */
enum WidgetKind : uint8_t {
    WK_NONE = 0,
    WK_RADIO,
    WK_TABS,
    WK_IMAGE_ANIM,
    WK_QRCODE,
    WK_DIGITAL_CLOCK,
    WK_CHART_SERIAL,
};

/* Base state: carries a kind tag so callers can safely classify a WIDGET
   state without dynamic_cast (RTTI is disabled per project convention). */
class WidgetStateBase : public OHOS::UiCapi::ViewState {
public:
    WidgetKind kind = WK_NONE;
};

/* ---- Color helper (matches main wrapper's UintToColorType) ---- */
OHOS::ColorType UintToColor(uint32_t color)
{
    OHOS::ColorType ct;
    ct.full = color;
    return ct;
}

/* ---- Type guard helpers ---- */
OHOS::UIViewType NativeType(const OH_UI_ViewHandle *h)
{
    OHOS::UIView *v = OHOS::UiCapi::GetView(h);
    return v != nullptr ? v->GetViewType() : OHOS::UI_NUMBER_MAX;
}

/* ---- Radio listener adapter ---- */
class RadioListener : public OHOS::UICheckBox::OnChangeListener {
public:
    OH_UI_OnRadioChangeCallback cb = nullptr;
    OH_UI_ViewHandle *handle = nullptr;
    bool suppress = false;  /* set during programmatic SetChecked to
                               prevent the callback from firing (the plan
                               requires programmatic changes to NOT trigger
                               the callback, but UICheckBox::SetState
                               always calls OnChange). */

    explicit RadioListener(OH_UI_ViewHandle *h) : handle(h) {}
    ~RadioListener() override = default;

    bool OnChange(OHOS::UICheckBox::UICheckBoxState state) override
    {
        if (cb != nullptr && !suppress) {
            cb(handle, state == OHOS::UICheckBox::SELECTED);
        }
        return true;
    }
};

class RadioState : public WidgetStateBase {
public:
    OHOS::UIRadioButton *radio = nullptr;
    RadioListener *listener = nullptr;

    explicit RadioState(OHOS::UIRadioButton *r) : radio(r)
    {
        kind = WK_RADIO;
    }

    ~RadioState() override
    {
        delete listener;
        listener = nullptr;
    }

    void BeforeDelete() override
    {
        /* Clear the borrowed listener pointer on the native view before
           deleting the listener object (the native view is still alive at
           this point but is about to be deleted). */
        if (radio != nullptr && listener != nullptr) {
            radio->SetOnChangeListener(nullptr);
        }
        delete listener;
        listener = nullptr;
        radio = nullptr;
    }
};

/* ---- Tabs composition ---- */
constexpr int16_t TABS_DEFAULT_BAR_HEIGHT = 48;
constexpr int16_t TABS_LABEL_WIDTH = 96;

class TabsView : public OHOS::UIViewGroup {
public:
    void SetParts(OHOS::FlexLayout *bar, OHOS::UISwipeView *pages)
    {
        bar_ = bar;
        pages_ = pages;
        LayoutParts();
    }

    void SetWidth(int16_t width) override
    {
        UIViewGroup::SetWidth(width);
        LayoutParts();
    }

    void SetHeight(int16_t height) override
    {
        UIViewGroup::SetHeight(height);
        LayoutParts();
    }

    void LayoutParts()
    {
        if (bar_ == nullptr || pages_ == nullptr) {
            return;
        }
        const int16_t width = GetWidth();
        const int16_t barHeight = bar_->GetHeight();
        const int16_t pageHeight = GetHeight() > barHeight ? GetHeight() - barHeight : 0;
        bar_->SetWidth(width);
        bar_->LayoutChildren();
        pages_->SetPosition(0, barHeight, width, pageHeight);
    }

private:
    OHOS::FlexLayout *bar_ = nullptr;
    OHOS::UISwipeView *pages_ = nullptr;
};

/* Click listener for a single tab label (fixes SRC defect: SRC had no
   label-click switching). */
class TabLabelClickListener : public OHOS::UIView::OnClickListener {
public:
    uint32_t index = 0;
    class TabsState *state = nullptr;

    TabLabelClickListener(uint32_t idx, TabsState *st) : index(idx), state(st) {}
    ~TabLabelClickListener() override = default;

    bool OnClick(OHOS::UIView &view, const OHOS::ClickEvent &event) override;
};

/* Swipe listener: keeps label bar in sync with swipe gestures and
   dispatches the C-level tab-change callback. */
class TabsSwipeListener : public OHOS::UISwipeView::OnSwipeListener {
public:
    class TabsState *state = nullptr;
    explicit TabsSwipeListener(TabsState *st) : state(st) {}
    ~TabsSwipeListener() override = default;
    void OnSwipe(OHOS::UISwipeView &view) override;
};

class TabsState : public WidgetStateBase {
public:
    TabsView *root = nullptr;               /* == handle's view (not owned by state) */
    OHOS::FlexLayout *labelBar = nullptr;    /* owned child of root */
    OHOS::UISwipeView *swipe = nullptr;      /* owned child of root */
    std::vector<OHOS::UILabel *> labels;     /* owned by labelBar */
    std::vector<TabLabelClickListener *> clickListeners; /* owned by state */
    TabsSwipeListener *swipeListener = nullptr;           /* owned by state */
    OH_UI_OnTabChangeCallback cb = nullptr;
    OH_UI_ViewHandle *handle = nullptr;      /* back-pointer for callback */

    explicit TabsState(OH_UI_ViewHandle *h) : handle(h)
    {
        kind = WK_TABS;
    }

    ~TabsState() override
    {
        for (auto *cl : clickListeners) {
            delete cl;
        }
        clickListeners.clear();
        delete swipeListener;
        swipeListener = nullptr;
    }

    void BeforeDelete() override
    {
        /* UIViewGroup does not destroy its children. Detach the caller's
           pages and release the views created by the tabs container. */
        root->SetParts(nullptr, nullptr);
        if (swipe != nullptr) {
            swipe->SetOnSwipeListener(nullptr);
            swipe->RemoveAll();
            root->Remove(swipe);
            delete swipe;
            swipe = nullptr;
        }
        if (labelBar != nullptr) {
            labelBar->RemoveAll();
            for (auto *label : labels) {
                label->SetOnClickListener(nullptr);
                delete label;
            }
            labels.clear();
            root->Remove(labelBar);
            delete labelBar;
            labelBar = nullptr;
        }
        root = nullptr;
    }

    void RefreshSelection(uint32_t selected)
    {
        for (size_t i = 0; i < labels.size(); i++) {
            if (labels[i] == nullptr) {
                continue;
            }
            bool isSel = (static_cast<uint32_t>(i) == selected);
            labels[i]->SetStyle(OHOS::STYLE_BACKGROUND_COLOR,
                                isSel ? OHOS::Color::Black().full : OHOS::Color::White().full);
            labels[i]->SetStyle(OHOS::STYLE_TEXT_COLOR,
                                isSel ? OHOS::Color::White().full : OHOS::Color::Gray().full);
        }
    }
};

bool TabLabelClickListener::OnClick(OHOS::UIView &view, const OHOS::ClickEvent &event)
{
    if (state == nullptr || state->swipe == nullptr) {
        return true;
    }
    uint16_t cur = static_cast<uint16_t>(index);
    state->swipe->SetCurrentPage(cur, false);
    state->RefreshSelection(index);
    if (state->cb != nullptr) {
        state->cb(state->handle, static_cast<int32>(index));
    }
    return true;
}

void TabsSwipeListener::OnSwipe(OHOS::UISwipeView &view)
{
    if (state == nullptr) {
        return;
    }
    uint32_t cur = view.GetCurrentPage();
    state->RefreshSelection(cur);
    if (state->cb != nullptr) {
        state->cb(state->handle, static_cast<int32>(cur));
    }
}

/* ---- ImageAnimator state: owns the converted ImageAnimatorInfo array ---- */
class ImageAnimatorState : public WidgetStateBase {
public:
    OHOS::UIImageAnimatorView *anim = nullptr;
    OHOS::ImageAnimatorInfo *infoArray = nullptr;
    uint8_t count = 0;

    explicit ImageAnimatorState(OHOS::UIImageAnimatorView *v) : anim(v)
    {
        kind = WK_IMAGE_ANIM;
    }

    ~ImageAnimatorState() override
    {
        /* The animator is already deleted (OH_UI_View_Delete step 4) before
           the state destructor runs.  Safe to free the borrowed array. */
        delete[] infoArray;
        infoArray = nullptr;
    }

    void BeforeDelete() override
    {
        /* Animator is still alive.  The array is borrowed by the animator
           (imageSrc_ pointer).  The animator's destructor is empty so it
           won't access the array; we free it in the destructor (after the
           animator is gone) to be safe. */
        anim = nullptr;
    }
};

/* ---- Qrcode state: owns the content copy ---- */
class QrcodeState : public WidgetStateBase {
public:
    OHOS::UIQrcode *qr = nullptr;
    char *content = nullptr;   /* owned copy of the last SetContent text */

    explicit QrcodeState(OHOS::UIQrcode *q) : qr(q)
    {
        kind = WK_QRCODE;
    }

    ~QrcodeState() override
    {
        delete[] content;
        content = nullptr;
    }

    void BeforeDelete() override
    {
        qr = nullptr;
    }
};

/* ---- DigitalClock state: owns the refresh animator ---- */
constexpr uint32_t CLOCK_REFRESH_INTERVAL_MS = 1000;
class DigitalClockAnimatorCallback : public OHOS::AnimatorCallback {
public:
    OHOS::UIDigitalClock *clock = nullptr;
    explicit DigitalClockAnimatorCallback(OHOS::UIDigitalClock *c) : clock(c) {}
    ~DigitalClockAnimatorCallback() override = default;

    void Callback(OHOS::UIView *view) override
    {
        if (clock == nullptr) {
            return;
        }
        time_t t = time(nullptr);
        struct tm lt {};
        struct tm *ret = localtime_r(&t, &lt);
        if (ret == nullptr) {
            return;
        }
        clock->SetTime24Hour(static_cast<uint8_t>(lt.tm_hour),
                             static_cast<uint8_t>(lt.tm_min),
                             static_cast<uint8_t>(lt.tm_sec));
    }

    void OnStop(OHOS::UIView &view) override {}
};

class DigitalClockState : public WidgetStateBase {
public:
    OHOS::UIDigitalClock *clock = nullptr;
    OHOS::Animator *animator = nullptr;
    DigitalClockAnimatorCallback *callback = nullptr;

    explicit DigitalClockState(OHOS::UIDigitalClock *c) : clock(c)
    {
        kind = WK_DIGITAL_CLOCK;
    }

    ~DigitalClockState() override
    {
        /* Clock is already deleted (step 4). Stop + delete animator and
           callback here. */
        if (animator != nullptr) {
            animator->Stop();
            delete animator;
            animator = nullptr;
        }
        delete callback;
        callback = nullptr;
    }

    void BeforeDelete() override
    {
        /* Stop the animator before the clock is deleted to prevent it
           from calling Callback on a dangling pointer. */
        if (animator != nullptr) {
            animator->Stop();
        }
        if (callback != nullptr) {
            callback->clock = nullptr;
        }
        clock = nullptr;
    }
};

/* ---- Chart state: tracks serials transferred to the chart ----
 * The framework's UIChart::~UIChart() calls ClearDataSerial() which only
 * removes list nodes but does NOT delete the UIChartDataSerial objects.
 * So the wrapper must own and delete them when the chart is destroyed. */
class ChartState : public WidgetStateBase {
public:
    OHOS::UIChart *chart = nullptr;
    std::vector<OHOS::UIChartDataSerial *> serials; /* transferred serials */

    explicit ChartState(OHOS::UIChart *c) : chart(c)
    {
        kind = WK_NONE; /* Chart itself is identified by GetViewType, not kind */
    }

    ~ChartState() override
    {
        /* Chart is already deleted (OH_UI_View_Delete step 4).  The
           framework's ~UIChart did NOT delete the serial objects (only
           list nodes), so we must delete them here. */
        for (auto *s : serials) {
            delete s;
        }
        serials.clear();
        chart = nullptr;
    }

    void BeforeDelete() override
    {
        /* Chart is still alive.  Clear the serial list in the native chart
           to prevent dangling list-node references during chart deletion.
           ClearDataSerial unbinds (BindToChart(nullptr)) and removes list
           nodes but does not delete the serial objects. */
        if (chart != nullptr) {
            chart->ClearDataSerial();
        }
    }
};

/* ---- Chart Serial state ---- */
class ChartSerialState : public WidgetStateBase {
public:
    OHOS::UIChartDataSerial *serial = nullptr;
    bool transferred = false;   /* transferred-ownership flag */

    explicit ChartSerialState(OHOS::UIChartDataSerial *s) : serial(s)
    {
        kind = WK_CHART_SERIAL;
    }

    ~ChartSerialState() override
    {
        /* If never transferred to a chart, the serial is ours to delete.
           If transferred, the ChartState destructor owns it.  The carrier
           UIView is deleted by OH_UI_View_Delete. */
        if (!transferred && serial != nullptr) {
            delete serial;
        }
        serial = nullptr;
    }

    void BeforeDelete() override
    {
        /* Nothing to clear on the carrier UIView.  The serial is either
           already owned by a ChartState (transferred) or will be deleted
           in the destructor. */
    }
};

/* ---- Template helper: get or create WIDGET state of a specific type ---- */
template <typename T, typename V>
T *GetOrCreateWidgetState(OH_UI_ViewHandle *handle, V *view)
{
    auto *existing = OHOS::UiCapi::GetState(handle, OHOS::UiCapi::StateSlot::WIDGET);
    if (existing != nullptr) {
        return static_cast<T *>(existing);
    }
    auto *st = new (std::nothrow) T(view);
    if (st == nullptr) {
        return nullptr;
    }
    if (!OHOS::UiCapi::SetState(handle, OHOS::UiCapi::StateSlot::WIDGET, st)) {
        delete st;
        return nullptr;
    }
    return st;
}

/* GUI-thread-owned live handles. Validate membership BEFORE dereferencing a
 * supplied pointer; reading a magic/valid field after Delete is a use-after-free.
 * Nodes are intrusive so registering/removing a handle allocates no extra memory.
 * As with other raw-pointer handles, an address reused by a new object cannot
 * distinguish a stale alias from the new handle. */
OH_UI_Spannable *g_liveSpannables = nullptr;

/* ---- Validate a spannable handle ---- */
OH_UI_Spannable *ValidSpannable(OH_UI_Spannable *s)
{
    for (auto *live = g_liveSpannables; live != nullptr; live = live->liveNext) {
        if (live == s) {
            return live->valid && live->spannable != nullptr ? live : nullptr;
        }
    }
    return nullptr;
}

// The public offsets are bytes. The renderer indexes Unicode characters.
bool SpanIndex(const OH_UI_Spannable *s, uint32_t offset, uint16_t &index, bool allowEnd)
{
    if (s->textCopy == nullptr) {
        return false;
    }
    const size_t length = std::strlen(s->textCopy);
    if (offset > length || (!allowEnd && offset == length) ||
        (static_cast<uint8_t>(s->textCopy[offset]) & 0xc0u) == 0x80u) {
        return false;
    }
    index = 0;
    for (uint32_t i = 0; i < offset; ++i) {
        if ((static_cast<uint8_t>(s->textCopy[i]) & 0xc0u) != 0x80u) {
            ++index;
        }
    }
    return true;
}

bool SpanRange(const OH_UI_Spannable *s, uint32_t start, uint32_t end, uint16_t &first, uint16_t &last)
{
    return start <= end && SpanIndex(s, start, first, true) && SpanIndex(s, end, last, true);
}

} /* anonymous namespace */

/* ===== G-06: Radio ===== */

OH_UI_ViewHandle *OH_UI_Radio_Create(void)
{
    auto *radio = new (std::nothrow) OHOS::UIRadioButton();
    if (radio == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = OHOS::UiCapi::AdoptView(radio);
    if (handle == nullptr) {
        /* AdoptView already deleted radio on failure. */
        return nullptr;
    }
    return handle;
}

OH_UI_ErrCode OH_UI_Radio_SetGroup(OH_UI_ViewHandle *radio, const char *groupName)
{
    if (radio == nullptr || groupName == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(radio) != OHOS::UI_RADIO_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(radio);
    static_cast<OHOS::UIRadioButton *>(v)->SetName(groupName);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Radio_SetChecked(OH_UI_ViewHandle *radio, boolean checked)
{
    if (radio == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(radio) != OHOS::UI_RADIO_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(radio);
    auto *rb = static_cast<OHOS::UIRadioButton *>(v);

    /* Suppress the OnChange callback during programmatic SetState (the
       plan requires programmatic changes to NOT trigger the callback).
       UICheckBox::SetState always calls onStateChangeListener_->OnChange,
       so we set the suppress flag on our listener before calling SetState
       and clear it afterwards.  If no listener is registered, SetState
       has nothing to call and no suppression is needed. */
    RadioListener *listener = nullptr;
    auto *existing = OHOS::UiCapi::GetState(radio, OHOS::UiCapi::StateSlot::WIDGET);
    if (existing != nullptr) {
        auto *ws = static_cast<WidgetStateBase *>(existing);
        if (ws->kind == WK_RADIO) {
            listener = static_cast<RadioState *>(ws)->listener;
            if (listener != nullptr) {
                listener->suppress = true;
            }
        }
    }

    rb->SetState(checked ? OHOS::UICheckBox::SELECTED : OHOS::UICheckBox::UNSELECTED);

    if (listener != nullptr) {
        listener->suppress = false;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Radio_IsChecked(OH_UI_ViewHandle *radio, boolean *checked)
{
    if (radio == nullptr || checked == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(radio) != OHOS::UI_RADIO_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(radio);
    *checked = (static_cast<OHOS::UIRadioButton *>(v)->GetState() == OHOS::UICheckBox::SELECTED);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Radio_SetOnChangeListener(OH_UI_ViewHandle *radio, OH_UI_OnRadioChangeCallback cb)
{
    if (radio == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(radio) != OHOS::UI_RADIO_BUTTON) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(radio);
    auto *rb = static_cast<OHOS::UIRadioButton *>(v);

    RadioState *st = GetOrCreateWidgetState<RadioState>(radio, rb);
    if (st == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    if (st->listener == nullptr) {
        st->listener = new (std::nothrow) RadioListener(radio);
        if (st->listener == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        rb->SetOnChangeListener(st->listener);
    }
    /* Update the callback inside the existing listener (idempotent
       re-register; NULL unbinds). */
    st->listener->cb = cb;
    return OH_UI_ERR_OK;
}

/* ===== G-07: Tabs ===== */

static OH_UI_ViewHandle *CreateTabsWithParts(TabsView *root, OHOS::FlexLayout *labelBar, OHOS::UISwipeView *swipe)
{
    OH_UI_ViewHandle *handle = OHOS::UiCapi::AdoptView(root);
    if (handle == nullptr) {
        delete labelBar;
        delete swipe;
        return nullptr;
    }
    auto *st = new (std::nothrow) TabsState(handle);
    if (st == nullptr) {
        delete labelBar;
        delete swipe;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    st->root = root;
    st->labelBar = labelBar;
    st->swipe = swipe;
    st->swipeListener = new (std::nothrow) TabsSwipeListener(st);
    if (st->swipeListener == nullptr) {
        delete labelBar;
        delete swipe;
        delete st;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    labelBar->SetLayoutDirection(OHOS::LAYOUT_HOR);
    labelBar->SetStyle(OHOS::STYLE_BACKGROUND_COLOR, OHOS::Color::Black().full);
    labelBar->SetHeight(TABS_DEFAULT_BAR_HEIGHT);
    root->Add(labelBar);
    root->Add(swipe);
    root->SetParts(labelBar, swipe);
    swipe->SetOnSwipeListener(st->swipeListener);
    if (!OHOS::UiCapi::SetState(handle, OHOS::UiCapi::StateSlot::WIDGET, st)) {
        swipe->SetOnSwipeListener(nullptr);
        root->SetParts(nullptr, nullptr);
        root->Remove(labelBar);
        root->Remove(swipe);
        delete labelBar;
        delete swipe;
        delete st;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    return handle;
}

OH_UI_ViewHandle *OH_UI_Tabs_Create(void)
{
    auto *root = new (std::nothrow) TabsView();
    if (root == nullptr) {
        return nullptr;
    }
    auto *labelBar = new (std::nothrow) OHOS::FlexLayout();
    auto *swipe = new (std::nothrow) OHOS::UISwipeView();
    if (labelBar == nullptr || swipe == nullptr) {
        delete root;
        delete labelBar;
        delete swipe;
        return nullptr;
    }
    return CreateTabsWithParts(root, labelBar, swipe);
}

static TabsState *AsTabs(OH_UI_ViewHandle *tabs)
{
    auto *st = OHOS::UiCapi::GetState(tabs, OHOS::UiCapi::StateSlot::WIDGET);
    if (st == nullptr) {
        return nullptr;
    }
    auto *ws = static_cast<WidgetStateBase *>(st);
    return ws->kind == WK_TABS ? static_cast<TabsState *>(ws) : nullptr;
}

OH_UI_ErrCode OH_UI_Tabs_AddTab(OH_UI_ViewHandle *tabs, const char *label, OH_UI_ViewHandle *page)
{
    TabsState *st = AsTabs(tabs);
    if (st == nullptr || label == nullptr || page == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *pageView = OHOS::UiCapi::GetView(page);
    if (pageView == nullptr || pageView->GetParent() != nullptr || st->labels.size() > INT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    for (OHOS::UIView *ancestor = st->root; ancestor != nullptr; ancestor = ancestor->GetParent()) {
        if (pageView == ancestor) {
            return OH_UI_ERR_INVALID_PARAM;
        }
    }
    auto *tabLabel = new (std::nothrow) OHOS::UILabel();
    if (tabLabel == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    tabLabel->SetText(label);
    tabLabel->SetWidth(TABS_LABEL_WIDTH);
    tabLabel->SetHeight(st->labelBar != nullptr ? st->labelBar->GetHeight() : TABS_DEFAULT_BAR_HEIGHT);
    uint32_t index = static_cast<uint32_t>(st->labels.size());
    auto *clickListener = new (std::nothrow) TabLabelClickListener(index, st);
    if (clickListener == nullptr) {
        delete tabLabel;
        return OH_UI_ERR_NO_MEMORY;
    }
    tabLabel->SetTouchable(true);
    tabLabel->SetOnClickListener(clickListener);
    st->labels.push_back(tabLabel);
    st->clickListeners.push_back(clickListener);
    if (st->labelBar != nullptr) {
        st->labelBar->Add(tabLabel);
    }
    if (st->swipe != nullptr) {
        st->swipe->Add(pageView);
    }
    st->root->LayoutParts();
    st->RefreshSelection(st->swipe->GetCurrentPage());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Tabs_SetTabBarHeight(OH_UI_ViewHandle *tabs, int32 height)
{
    TabsState *st = AsTabs(tabs);
    if (st == nullptr || height <= 0 || height > INT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    int16_t h = static_cast<int16_t>(height);
    if (st->labelBar != nullptr) {
        st->labelBar->SetHeight(h);
    }
    for (auto *lbl : st->labels) {
        if (lbl != nullptr) {
            lbl->SetHeight(h);
        }
    }
    st->root->LayoutParts();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Tabs_SetTabBarColor(OH_UI_ViewHandle *tabs, uint32 color)
{
    TabsState *st = AsTabs(tabs);
    if (st == nullptr || st->labelBar == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    st->labelBar->SetStyle(OHOS::STYLE_BACKGROUND_COLOR, UintToColor(color).full);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Tabs_SetCurrentTab(OH_UI_ViewHandle *tabs, int32 index)
{
    TabsState *st = AsTabs(tabs);
    if (st == nullptr || st->swipe == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (index < 0 || static_cast<uint32_t>(index) >= st->labels.size()) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    st->swipe->SetCurrentPage(static_cast<uint16_t>(index), false);
    st->RefreshSelection(static_cast<uint32_t>(index));
    if (st->cb != nullptr) {
        st->cb(st->handle, index);
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Tabs_GetCurrentTab(OH_UI_ViewHandle *tabs, int32 *index)
{
    TabsState *st = AsTabs(tabs);
    if (st == nullptr || index == nullptr || st->swipe == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *index = static_cast<int32>(st->swipe->GetCurrentPage());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Tabs_SetSwipeAnimatorTime(OH_UI_ViewHandle *tabs, uint32 ms)
{
    TabsState *st = AsTabs(tabs);
    if (st == nullptr || st->swipe == nullptr || ms > UINT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    st->swipe->SetAnimatorTime(static_cast<uint16_t>(ms));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Tabs_SetOnTabChangeListener(OH_UI_ViewHandle *tabs, OH_UI_OnTabChangeCallback cb)
{
    TabsState *st = AsTabs(tabs);
    if (st == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    st->cb = cb;
    return OH_UI_ERR_OK;
}

/* ===== G-08: Spannable ===== */

OH_UI_Spannable *OH_UI_Spannable_Create(void)
{
    auto *ss = new (std::nothrow) OHOS::SpannableString();
    if (ss == nullptr) {
        return nullptr;
    }
    auto *handle = new (std::nothrow) OH_UI_Spannable();
    if (handle == nullptr) {
        delete ss;
        return nullptr;
    }
    handle->liveNext = g_liveSpannables;
    g_liveSpannables = handle;
    handle->spannable = ss;
    handle->textCopy = nullptr;
    handle->valid = true;
    return handle;
}

OH_UI_ErrCode OH_UI_Spannable_Delete(OH_UI_Spannable *spannable)
{
    if (ValidSpannable(spannable) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto **link = &g_liveSpannables;
    while (*link != spannable) {
        link = &(*link)->liveNext;
    }
    *link = spannable->liveNext;
    spannable->liveNext = nullptr;
    spannable->valid = false;
    delete spannable->spannable;
    spannable->spannable = nullptr;
    delete[] spannable->textCopy;
    spannable->textCopy = nullptr;
    delete spannable;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_SetText(OH_UI_Spannable *spannable, const char *text)
{
    if (ValidSpannable(spannable) == nullptr || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    size_t len = std::strlen(text);
    if (len > 0xFFFF) {
        return OH_UI_ERR_INVALID_PARAM; /* span indices are uint16 */
    }
    char *copy = new (std::nothrow) char[len + 1];
    if (copy == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    if (memcpy_s(copy, len + 1, text, len + 1) != EOK) {
        delete[] copy;
        return OH_UI_ERR_INVALID_PARAM;
    }
    delete[] spannable->textCopy;
    spannable->textCopy = copy;
    spannable->spannable->Reset();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_SetFontSize(OH_UI_Spannable *spannable, uint8 size, uint32 start, uint32 end)
{
    uint16_t first;
    uint16_t last;
    if (ValidSpannable(spannable) == nullptr || !SpanRange(spannable, start, end, first, last)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    spannable->spannable->SetFontSize(size, first, last);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_SetForegroundColor(OH_UI_Spannable *spannable, uint32 color, uint32 start, uint32 end)
{
    uint16_t first;
    uint16_t last;
    if (ValidSpannable(spannable) == nullptr || !SpanRange(spannable, start, end, first, last)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    spannable->spannable->SetForegroundColor(UintToColor(color),
                                             first, last);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_SetBackgroundColor(OH_UI_Spannable *spannable, uint32 color, uint32 start, uint32 end)
{
    uint16_t first;
    uint16_t last;
    if (ValidSpannable(spannable) == nullptr || !SpanRange(spannable, start, end, first, last)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    spannable->spannable->SetBackgroundColor(UintToColor(color),
                                             first, last);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_SetStyleRange(OH_UI_Spannable *spannable, OH_UI_TextStyle style,
                                            uint32 start, uint32 end)
{
    uint16_t first;
    uint16_t last;
    if (ValidSpannable(spannable) == nullptr || !SpanRange(spannable, start, end, first, last)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (style > OH_UI_TEXT_STYLE_BOLD_ITALIC) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    spannable->spannable->SetTextStyle(static_cast<OHOS::TextStyle>(style),
                                       first, last);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_Reset(OH_UI_Spannable *spannable)
{
    if (ValidSpannable(spannable) == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    delete[] spannable->textCopy;
    spannable->textCopy = nullptr;
    spannable->spannable->Reset();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_SetFontSizeScale(OH_UI_Spannable *spannable, float ratio)
{
    if (ValidSpannable(spannable) == nullptr || !std::isfinite(ratio) || ratio <= 0.0f) {
        return OH_UI_ERR_INVALID_PARAM;
    }
#if defined(CONFIG_SCALE_FONT_SIZE) && (CONFIG_SCALE_FONT_SIZE == 1)
    spannable->spannable->SetFontSizeScale(ratio);
    return OH_UI_ERR_OK;
#else
    return OH_UI_ERR_NOT_SUPPORTED;
#endif
}

OH_UI_ErrCode OH_UI_Spannable_SetLineBackgroundColor(OH_UI_Spannable *spannable, uint32 value, uint32 start, uint32 end)
{
    uint16_t first;
    uint16_t last;
    if (ValidSpannable(spannable) == nullptr || !SpanRange(spannable, start, end, first, last)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    spannable->spannable->SetLineBackgroundColor(UintToColor(value), first, last);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_SetFontId(OH_UI_Spannable *spannable, uint16 value, uint32 start, uint32 end)
{
    uint16_t first;
    uint16_t last;
    if (ValidSpannable(spannable) == nullptr || !SpanRange(spannable, start, end, first, last)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    spannable->spannable->SetFontId(value, first, last);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_GetTextStyle(OH_UI_Spannable *spannable, uint32 offset, OH_UI_TextStyle *value)
{
    uint16_t index;
    if (ValidSpannable(spannable) == nullptr || value == nullptr || !SpanIndex(spannable, offset, index, false)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::TextStyle native {};
    if (!spannable->spannable->GetTextStyle(index, native)) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    *value = static_cast<OH_UI_TextStyle>(native);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_GetFontSize(OH_UI_Spannable *spannable, uint32 offset, uint8 *value)
{
    uint16_t index;
    if (ValidSpannable(spannable) == nullptr || value == nullptr || !SpanIndex(spannable, offset, index, false)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint8_t native {};
    if (!spannable->spannable->GetFontSize(index, native)) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    *value = native;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_GetFontId(OH_UI_Spannable *spannable, uint32 offset, uint16 *value)
{
    uint16_t index;
    if (ValidSpannable(spannable) == nullptr || value == nullptr || !SpanIndex(spannable, offset, index, false)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    uint16_t native {};
    if (!spannable->spannable->GetFontId(index, native)) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    *value = native;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_GetForegroundColor(OH_UI_Spannable *spannable, uint32 offset, uint32 *value)
{
    uint16_t index;
    if (ValidSpannable(spannable) == nullptr || value == nullptr || !SpanIndex(spannable, offset, index, false)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::ColorType native {};
    if (!spannable->spannable->GetForegroundColor(index, native)) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    *value = OHOS::Color::ColorTo32(native);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_GetBackgroundColor(OH_UI_Spannable *spannable, uint32 offset, uint32 *value)
{
    uint16_t index;
    if (ValidSpannable(spannable) == nullptr || value == nullptr || !SpanIndex(spannable, offset, index, false)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::ColorType native {};
    if (!spannable->spannable->GetBackgroundColor(index, native)) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    *value = OHOS::Color::ColorTo32(native);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Spannable_GetLineBackgroundColor(OH_UI_Spannable *spannable, uint32 offset, uint32 *value)
{
    uint16_t index;
    if (ValidSpannable(spannable) == nullptr || value == nullptr || !SpanIndex(spannable, offset, index, false)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::ColorType native {};
    if (!spannable->spannable->GetLineBackgroundColor(index, native)) {
        return OH_UI_ERR_NOT_SUPPORTED;
    }
    *value = OHOS::Color::ColorTo32(native);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Label_SetSpannableText(OH_UI_ViewHandle *label, OH_UI_Spannable *spannable)
{
    if (label == nullptr || ValidSpannable(spannable) == nullptr || spannable->textCopy == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(label) != OHOS::UI_LABEL) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(label);
    auto *lbl = static_cast<OHOS::UILabel *>(v);
    /* Deep copy: first set the raw text, then the spannable (which the
       framework copies via SetSpannableString).  After this call the
       caller may delete the spannable. */
    lbl->SetText(spannable->textCopy);
    lbl->SetText(spannable->spannable);
    return OH_UI_ERR_OK;
}

/* ===== G-09: ImageAnimator ===== */

OH_UI_ViewHandle *OH_UI_ImageAnimator_Create(void)
{
    auto *anim = new (std::nothrow) OHOS::UIImageAnimatorView();
    if (anim == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = OHOS::UiCapi::AdoptView(anim);
    if (handle == nullptr) {
        return nullptr;
    }
    auto *st = new (std::nothrow) ImageAnimatorState(anim);
    if (st == nullptr) {
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    if (!OHOS::UiCapi::SetState(handle, OHOS::UiCapi::StateSlot::WIDGET, st)) {
        delete st;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    return handle;
}

OH_UI_ErrCode OH_UI_ImageAnimator_SetImages(OH_UI_ViewHandle *animator,
                                            const OH_UI_ImageAnimatorItem *images, uint32 count)
{
    if (animator == nullptr || images == nullptr || count == 0 || count > UINT8_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(animator) != OHOS::UI_IMAGE_ANIMATOR_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(animator);
    auto *anim = static_cast<OHOS::UIImageAnimatorView *>(v);

    /* Get or create state for array ownership. */
    auto *existing = OHOS::UiCapi::GetState(animator, OHOS::UiCapi::StateSlot::WIDGET);
    ImageAnimatorState *st = nullptr;
    if (existing != nullptr) {
        auto *ws = static_cast<WidgetStateBase *>(existing);
        st = ws->kind == WK_IMAGE_ANIM ? static_cast<ImageAnimatorState *>(ws) : nullptr;
    }
    if (st == nullptr) {
        st = new (std::nothrow) ImageAnimatorState(anim);
        if (st == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        if (!OHOS::UiCapi::SetState(animator, OHOS::UiCapi::StateSlot::WIDGET, st)) {
            delete st;
            return OH_UI_ERR_NO_MEMORY;
        }
    }

    /* Build the converted ImageAnimatorInfo array.  Path pointers are
       borrowed from the caller's OH_UI_ImageAnimatorItem array (the API
       contract states the caller keeps them alive while the animator is
       in use). */
    auto *buf = new (std::nothrow) OHOS::ImageAnimatorInfo[count];
    if (buf == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (images[i].path == nullptr || !FitsInt16(images[i].x) || !FitsInt16(images[i].y) ||
            !FitsInt16(images[i].width) || !FitsInt16(images[i].height)) {
            delete[] buf;
            return OH_UI_ERR_INVALID_PARAM;
        }
        buf[i].imagePath = images[i].path;
        buf[i].pos = {static_cast<int16_t>(images[i].x), static_cast<int16_t>(images[i].y)};
        buf[i].width = static_cast<int16_t>(images[i].width);
        buf[i].height = static_cast<int16_t>(images[i].height);
        buf[i].imageType = OHOS::IMG_SRC_FILE_PATH;
    }
    /* Free any prior array, then store the new one. */
    delete[] st->infoArray;
    st->infoArray = buf;
    st->count = static_cast<uint8_t>(count);
    anim->SetImageAnimatorSrc(buf, static_cast<uint8_t>(count));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ImageAnimator_SetUpdateTime(OH_UI_ViewHandle *animator, uint32 ms)
{
    if (animator == nullptr || NativeType(animator) != OHOS::UI_IMAGE_ANIMATOR_VIEW || ms > UINT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(animator);
    static_cast<OHOS::UIImageAnimatorView *>(v)->SetTimeOfUpdate(static_cast<uint16_t>(ms));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ImageAnimator_SetRepeat(OH_UI_ViewHandle *animator, boolean repeat)
{
    if (animator == nullptr || NativeType(animator) != OHOS::UI_IMAGE_ANIMATOR_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(animator);
    static_cast<OHOS::UIImageAnimatorView *>(v)->SetRepeat(repeat);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ImageAnimator_SetRepeatTimes(OH_UI_ViewHandle *animator, uint32 times)
{
    if (animator == nullptr || NativeType(animator) != OHOS::UI_IMAGE_ANIMATOR_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(animator);
    static_cast<OHOS::UIImageAnimatorView *>(v)->SetRepeatTimes(times);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ImageAnimator_Start(OH_UI_ViewHandle *animator)
{
    if (animator == nullptr || NativeType(animator) != OHOS::UI_IMAGE_ANIMATOR_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(animator);
    static_cast<OHOS::UIImageAnimatorView *>(v)->Start();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ImageAnimator_Stop(OH_UI_ViewHandle *animator)
{
    if (animator == nullptr || NativeType(animator) != OHOS::UI_IMAGE_ANIMATOR_VIEW) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(animator);
    static_cast<OHOS::UIImageAnimatorView *>(v)->Stop();
    return OH_UI_ERR_OK;
}

/* ===== G-10: Qrcode ===== */

OH_UI_ViewHandle *OH_UI_Qrcode_Create(void)
{
    auto *qr = new (std::nothrow) OHOS::UIQrcode();
    if (qr == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = OHOS::UiCapi::AdoptView(qr);
    if (handle == nullptr) {
        return nullptr;
    }
    auto *st = new (std::nothrow) QrcodeState(qr);
    if (st == nullptr) {
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    if (!OHOS::UiCapi::SetState(handle, OHOS::UiCapi::StateSlot::WIDGET, st)) {
        delete st;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    return handle;
}

OH_UI_ErrCode OH_UI_Qrcode_SetContent(OH_UI_ViewHandle *qrcode, const char *text)
{
    if (qrcode == nullptr || text == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(qrcode) != OHOS::UI_QRCODE) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(qrcode);
    auto *qr = static_cast<OHOS::UIQrcode *>(v);

    /* Get or create state. */
    auto *existing = OHOS::UiCapi::GetState(qrcode, OHOS::UiCapi::StateSlot::WIDGET);
    QrcodeState *st = nullptr;
    if (existing != nullptr) {
        auto *ws = static_cast<WidgetStateBase *>(existing);
        st = ws->kind == WK_QRCODE ? static_cast<QrcodeState *>(ws) : nullptr;
    }
    if (st == nullptr) {
        st = new (std::nothrow) QrcodeState(qr);
        if (st == nullptr) {
            return OH_UI_ERR_NO_MEMORY;
        }
        if (!OHOS::UiCapi::SetState(qrcode, OHOS::UiCapi::StateSlot::WIDGET, st)) {
            delete st;
            return OH_UI_ERR_NO_MEMORY;
        }
    }

    size_t len = std::strlen(text);
    char *copy = new (std::nothrow) char[len + 1];
    if (copy == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    if (memcpy_s(copy, len + 1, text, len + 1) != EOK) {
        delete[] copy;
        return OH_UI_ERR_INVALID_PARAM;
    }
    delete[] st->content;
    st->content = copy;
    qr->SetQrcodeInfo(copy, OHOS::Color::White(), OHOS::Color::Black());
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Qrcode_SetColors(OH_UI_ViewHandle *qrcode, uint32 backgroundColor, uint32 qrColor)
{
    if (qrcode == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(qrcode) != OHOS::UI_QRCODE) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto *existing = OHOS::UiCapi::GetState(qrcode, OHOS::UiCapi::StateSlot::WIDGET);
    if (existing == nullptr) {
        return OH_UI_ERR_INVALID_PARAM; /* no content set yet */
    }
    auto *ws = static_cast<WidgetStateBase *>(existing);
    if (ws->kind != WK_QRCODE) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto *st = static_cast<QrcodeState *>(ws);
    if (st->content == nullptr) {
        return OH_UI_ERR_INVALID_PARAM; /* SetContent must be called first */
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(qrcode);
    auto *qr = static_cast<OHOS::UIQrcode *>(v);
    qr->SetQrcodeInfo(st->content, UintToColor(backgroundColor), UintToColor(qrColor));
    return OH_UI_ERR_OK;
}

/* ===== G-11: AnalogClock ===== */

OH_UI_ViewHandle *OH_UI_AnalogClock_Create(void)
{
    auto *clock = new (std::nothrow) OHOS::UIAnalogClock();
    if (clock == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = OHOS::UiCapi::AdoptView(clock);
    if (handle == nullptr) {
        return nullptr;
    }
    return handle;
}

static bool ClockHandTypeValid(OH_UI_ClockHandType t)
{
    return t == OH_UI_CLOCK_HAND_HOUR || t == OH_UI_CLOCK_HAND_MINUTE || t == OH_UI_CLOCK_HAND_SECOND;
}

OH_UI_ErrCode OH_UI_AnalogClock_SetHandImage(OH_UI_ViewHandle *clock, OH_UI_ClockHandType handType,
                                             const char *path, int32 posX, int32 posY,
                                             int32 width, int32 height, int32 centerX, int32 centerY)
{
    if (clock == nullptr || path == nullptr || !ClockHandTypeValid(handType) ||
        !FitsInt16(posX) || !FitsInt16(posY) || !FitsInt16(centerX) || !FitsInt16(centerY)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* width/height drive an int16-backed TransformMap rect, so they must be
       positive and fit int16. Zero/negative or overflowed sizes are rejected. */
    if (width <= 0 || height <= 0 || !FitsInt16(width) || !FitsInt16(height)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(clock) != OHOS::UI_ANALOG_CLOCK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(clock);
    auto *ac = static_cast<OHOS::UIAnalogClock *>(v);
    /* Temporary UIImageView to hand the path over; the framework copies
       the image info via the image cache. */
    OHOS::UIImageView tmp;
    tmp.SetSrc(path);
    OHOS::Point position = {static_cast<int16_t>(posX), static_cast<int16_t>(posY)};
    OHOS::Point center = {static_cast<int16_t>(centerX), static_cast<int16_t>(centerY)};
    /* The native overload preserves the original ImageInfo pixels/stride and
       builds a scale->rotate->translate TransformMap from width/height. It
       returns false when the path cannot be resolved to a usable image, so
       the caller gets a real error instead of a silently dropped hand. */
    OHOS::Image image;
    if (!image.SetSrc(path)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::ImageHeader header {};
    image.GetHeader(header);
    if (header.width == 0 || header.height == 0) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return ac->SetHandImage(static_cast<OHOS::UIAnalogClock::HandType>(handType), tmp, position, center,
                            static_cast<int16_t>(width), static_cast<int16_t>(height)) ?
        OH_UI_ERR_OK : OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_AnalogClock_SetHandLine(OH_UI_ViewHandle *clock, OH_UI_ClockHandType handType,
    int32 posX, int32 posY, int32 centerX, int32 centerY,
    uint32 color, uint32 width, uint32 height)
{
    if (clock == nullptr || !ClockHandTypeValid(handType) || width > UINT16_MAX || height > UINT16_MAX ||
        !FitsInt16(posX) || !FitsInt16(posY) || !FitsInt16(centerX) || !FitsInt16(centerY)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(clock) != OHOS::UI_ANALOG_CLOCK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(clock);
    auto *ac = static_cast<OHOS::UIAnalogClock *>(v);
    OHOS::Point position = {static_cast<int16_t>(posX), static_cast<int16_t>(posY)};
    OHOS::Point center = {static_cast<int16_t>(centerX), static_cast<int16_t>(centerY)};
    ac->SetHandLine(static_cast<OHOS::UIAnalogClock::HandType>(handType), position, center,
                    UintToColor(color), static_cast<uint16_t>(width), static_cast<uint16_t>(height),
                    OHOS::OPA_OPAQUE);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_AnalogClock_SetWorkMode(OH_UI_ViewHandle *clock, OH_UI_ClockWorkMode mode)
{
    if (clock == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (mode != OH_UI_CLOCK_MODE_ALWAYS_ON && mode != OH_UI_CLOCK_MODE_NORMAL) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(clock) != OHOS::UI_ANALOG_CLOCK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(clock);
    static_cast<OHOS::UIAnalogClock *>(v)->SetWorkMode(
        static_cast<OHOS::UIAbstractClock::WorkMode>(mode));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_AnalogClock_SetTime(OH_UI_ViewHandle *clock, uint8 hour, uint8 minute, uint8 second)
{
    constexpr uint8_t hoursPerDay = 24;
    constexpr uint8_t minutesPerHour = 60;
    if (clock == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (hour >= hoursPerDay || minute >= minutesPerHour || second >= minutesPerHour) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(clock) != OHOS::UI_ANALOG_CLOCK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(clock);
    static_cast<OHOS::UIAnalogClock *>(v)->SetInitTime24Hour(hour, minute, second);
    return OH_UI_ERR_OK;
}

/* ===== G-11: DigitalClock ===== */

OH_UI_ViewHandle *OH_UI_DigitalClock_Create(void)
{
    auto *clock = new (std::nothrow) OHOS::UIDigitalClock();
    if (clock == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = OHOS::UiCapi::AdoptView(clock);
    if (handle == nullptr) {
        return nullptr;
    }
    auto *st = new (std::nothrow) DigitalClockState(clock);
    if (st == nullptr) {
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    st->callback = new (std::nothrow) DigitalClockAnimatorCallback(clock);
    if (st->callback == nullptr) {
        delete st;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    /* Repeat animator with 1000 ms period; fires the callback every second
       to read the system time and update the clock display. */
    st->animator = new (std::nothrow) OHOS::Animator(st->callback, clock, CLOCK_REFRESH_INTERVAL_MS, true);
    if (st->animator == nullptr) {
        delete st->callback;
        delete st;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    if (!OHOS::UiCapi::SetState(handle, OHOS::UiCapi::StateSlot::WIDGET, st)) {
        delete st->animator;
        delete st->callback;
        delete st;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    /* Initialize from system time immediately, then start the refresh. */
    st->callback->Callback(clock);
    st->animator->Start();
    return handle;
}

OH_UI_ErrCode OH_UI_DigitalClock_SetDisplayMode(OH_UI_ViewHandle *clock, OH_UI_ClockDisplayMode mode)
{
    if (clock == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (mode > OH_UI_CLOCK_DISPLAY_24_HOUR) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(clock) != OHOS::UI_DIGITAL_CLOCK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(clock);
    static_cast<OHOS::UIDigitalClock *>(v)->SetDisplayMode(
        static_cast<OHOS::UIDigitalClock::DisplayMode>(mode));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_DigitalClock_SetFont(OH_UI_ViewHandle *clock, const char *fontName, int32 fontSize)
{
    if (clock == nullptr || fontName == nullptr || fontSize <= 0 || fontSize > UINT8_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(clock) != OHOS::UI_DIGITAL_CLOCK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(clock);
    static_cast<OHOS::UIDigitalClock *>(v)->SetFont(fontName, static_cast<uint8_t>(fontSize));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_DigitalClock_SetColor(OH_UI_ViewHandle *clock, uint32 color)
{
    if (clock == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(clock) != OHOS::UI_DIGITAL_CLOCK) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(clock);
    static_cast<OHOS::UIDigitalClock *>(v)->SetColor(UintToColor(color));
    return OH_UI_ERR_OK;
}

/* ===== G-16: Chart ===== */

OH_UI_ViewHandle *OH_UI_Chart_Create(OH_UI_ChartType type)
{
    OHOS::UIChart *chart = nullptr;
    if (type == OH_UI_CHART_TYPE_PILLAR) {
        chart = new (std::nothrow) OHOS::UIChartPillar();
    } else if (type == OH_UI_CHART_TYPE_POLYLINE) {
        chart = new (std::nothrow) OHOS::UIChartPolyline();
    } else {
        return nullptr;
    }
    if (chart == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = OHOS::UiCapi::AdoptView(chart);
    if (handle == nullptr) {
        return nullptr;
    }
    /* Register a ChartState to track transferred serials (the framework
       does not delete serials in ~UIChart). */
    auto *st = new (std::nothrow) ChartState(chart);
    if (st == nullptr) {
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    if (!OHOS::UiCapi::SetState(handle, OHOS::UiCapi::StateSlot::WIDGET, st)) {
        delete st;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    return handle;
}

/* A serial is a HeapBase (not a UIView).  We use a plain UIView as a
   carrier for the OH_UI_ViewHandle and store the serial + transferred
   flag in the WIDGET-slot ChartSerialState.  The carrier UIView is
   deleted by OH_UI_View_Delete. */
OH_UI_ViewHandle *OH_UI_ChartSerial_Create(void)
{
    auto *carrier = new (std::nothrow) OHOS::UIView();
    if (carrier == nullptr) {
        return nullptr;
    }
    OH_UI_ViewHandle *handle = OHOS::UiCapi::AdoptView(carrier);
    if (handle == nullptr) {
        return nullptr;
    }
    auto *serial = new (std::nothrow) OHOS::UIChartDataSerial();
    if (serial == nullptr) {
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    auto *st = new (std::nothrow) ChartSerialState(serial);
    if (st == nullptr) {
        delete serial;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    if (!OHOS::UiCapi::SetState(handle, OHOS::UiCapi::StateSlot::WIDGET, st)) {
        delete st;
        delete serial;
        OH_UI_View_Delete(handle);
        return nullptr;
    }
    return handle;
}

static ChartSerialState *AsSerialState(OH_UI_ViewHandle *serial)
{
    auto *st = OHOS::UiCapi::GetState(serial, OHOS::UiCapi::StateSlot::WIDGET);
    if (st == nullptr) {
        return nullptr;
    }
    auto *ws = static_cast<WidgetStateBase *>(st);
    if (ws->kind != WK_CHART_SERIAL) {
        return nullptr;
    }
    auto *ss = static_cast<ChartSerialState *>(ws);
    return ss->transferred ? nullptr : ss;
}

OH_UI_ErrCode OH_UI_ChartSerial_SetMaxCount(OH_UI_ViewHandle *serial, uint32 count)
{
    ChartSerialState *st = AsSerialState(serial);
    if (st == nullptr || count == 0 || count > 0xFFFF) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (!st->serial->SetMaxDataCount(static_cast<uint16_t>(count))) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_ChartSerial_AddPoints(OH_UI_ViewHandle *serial, const OH_UI_ChartPoint *points, uint32 count)
{
    ChartSerialState *st = AsSerialState(serial);
    if (st == nullptr || points == nullptr || count == 0 || count > 0xFFFF) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Copy: translate to framework Points and hand over in one call. */
    OHOS::Point *buf = new (std::nothrow) OHOS::Point[count];
    if (buf == nullptr) {
        return OH_UI_ERR_NO_MEMORY;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (!FitsInt16(points[i].x) || !FitsInt16(points[i].y)) {
            delete[] buf;
            return OH_UI_ERR_INVALID_PARAM;
        }
        buf[i].x = static_cast<int16_t>(points[i].x);
        buf[i].y = static_cast<int16_t>(points[i].y);
    }
    bool ok = st->serial->AddPoints(buf, static_cast<uint16_t>(count));
    delete[] buf;
    return ok ? OH_UI_ERR_OK : OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_ChartSerial_SetLineColor(OH_UI_ViewHandle *serial, uint32 color)
{
    ChartSerialState *st = AsSerialState(serial);
    if (st == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    st->serial->SetLineColor(UintToColor(color));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Chart_AddSerial(OH_UI_ViewHandle *chart, OH_UI_ViewHandle *serial)
{
    if (chart == nullptr || serial == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(chart) != OHOS::UI_CHART) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    ChartSerialState *st = AsSerialState(serial);
    if (st == nullptr) {
        return OH_UI_ERR_INVALID_PARAM; /* already transferred or invalid */
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(chart);
    auto *c = static_cast<OHOS::UIChart *>(v);
    if (!c->AddDataSerial(st->serial)) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Track the serial in the chart's ChartState so it gets deleted when
       the chart is destroyed (the framework does not delete serials in
       ~UIChart). */
    auto *chartExisting = OHOS::UiCapi::GetState(chart, OHOS::UiCapi::StateSlot::WIDGET);
    if (chartExisting != nullptr) {
        /* ChartState is registered in Chart_Create; cast is safe (no RTTI
           needed because we check the WIDGET slot is not a serial/tabs/etc.
           — ChartState has kind=WK_NONE, so we verify it's not one of the
           other known kinds). */
        auto *ws = static_cast<WidgetStateBase *>(chartExisting);
        if (ws->kind != WK_RADIO && ws->kind != WK_TABS && ws->kind != WK_IMAGE_ANIM &&
            ws->kind != WK_QRCODE && ws->kind != WK_DIGITAL_CLOCK && ws->kind != WK_CHART_SERIAL) {
            auto *cs = static_cast<ChartState *>(chartExisting);
            cs->serials.push_back(st->serial);
        }
    }
    /* Ownership transferred: invalidate the serial handle so all further
       serial API calls (except OH_UI_View_Delete) return INVALID_PARAM. */
    st->transferred = true;
    st->serial = nullptr; /* prevent double-delete in state destructor */
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_Chart_SetAxisRange(OH_UI_ViewHandle *chart, boolean isX, uint32 min, uint32 max)
{
    if (chart == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(chart) != OHOS::UI_CHART) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (min >= max || min > 0xFFFF || max > 0xFFFF) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(chart);
    auto *c = static_cast<OHOS::UIChart *>(v);
    bool ok = isX ? c->GetXAxis().SetDataRange(static_cast<uint16_t>(min), static_cast<uint16_t>(max))
                  : c->GetYAxis().SetDataRange(static_cast<uint16_t>(min), static_cast<uint16_t>(max));
    return ok ? OH_UI_ERR_OK : OH_UI_ERR_INVALID_PARAM;
}

OH_UI_ErrCode OH_UI_Chart_Refresh(OH_UI_ViewHandle *chart)
{
    if (chart == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (NativeType(chart) != OHOS::UI_CHART) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UIView *v = OHOS::UiCapi::GetView(chart);
    static_cast<OHOS::UIChart *>(v)->RefreshChart();
    return OH_UI_ERR_OK;
}
