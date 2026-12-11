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

#include "oh_uitest.h"

#include <chrono>
#include <cstring>
#include <limits>
#include <list>
#include <new>
#include <stdexcept>
#include <thread>

#include "components/root_view.h"
#include "components/ui_edit_text.h"
#include "components/ui_label.h"
#include "components/ui_label_button.h"
#include "components/ui_tree_manager.h"
#include "dfx/event_injector.h"
#include "hal_tick.h"
#include "securec.h"
#if ENABLE_WINDOW
#include "window/window.h"
#endif

namespace {
using OHOS::Point;
using OHOS::RootView;
using OHOS::UITreeManager;
using OHOS::UIView;
using OHOS::UIViewGroup;

// View removal erases the entry. Opaque handles use IDs that are never reused so stale handles stay invalid.
struct ViewEntry {
    uintptr_t handleId;
    UIView* view;
};

class ViewHandles {
public:
    static ViewHandles& GetInstance()
    {
        static ViewHandles handles;
        return handles;
    }

    UiTestViewHandle* GetHandle(UIView* view)
    {
        if (view == nullptr) {
            return nullptr;
        }
        for (const auto& entry : entries_) {
            if (entry.view == view) {
                return reinterpret_cast<UiTestViewHandle*>(entry.handleId);
            }
        }
        if (nextHandleId_ == 0) {
            return nullptr;
        }
        const uintptr_t handleId = nextHandleId_;
        try {
            entries_.push_back({handleId, view});
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
        ++nextHandleId_;
        return reinterpret_cast<UiTestViewHandle*>(handleId);
    }

    UIView* GetView(UiTestViewHandle* handle) const
    {
        const uintptr_t handleId = reinterpret_cast<uintptr_t>(handle);
        for (const auto& entry : entries_) {
            if (entry.handleId == handleId && RootView::FindSubView(*RootView::GetInstance(), entry.view)) {
                return entry.view;
            }
        }
        return nullptr;
    }

private:
    ViewHandles()
    {
        UITreeManager::GetInstance().RegistViewLifeEvent(OnViewLifeEvent);
    }

    ~ViewHandles()
    {
        UITreeManager::GetInstance().UnregistViewLifeEvent(OnViewLifeEvent);
    }

    static void OnViewLifeEvent()
    {
        UIView* view = nullptr;
        UITreeManager::ViewLifeEvent event;
        UITreeManager::GetInstance().GetLastEvent(view, event);
        if (view == nullptr || event != UITreeManager::REMOVE) {
            return;
        }
        GetInstance().entries_.remove_if(
            [view](const ViewEntry& entry) { return RootView::FindSubView(*view, entry.view); });
    }

    uintptr_t nextHandleId_ = 1;
    std::list<ViewEntry> entries_;
};

template <typename Predicate>
UIView* FindMatchingView(UIView* view, const Predicate& matches)
{
    if (matches(*view)) {
        return view;
    }
    if (view->IsViewGroup()) {
        auto* group = static_cast<UIViewGroup*>(view);
        for (auto* child = group->GetChildrenHead(); child != nullptr; child = child->GetNextSibling()) {
            auto* matchingView = FindMatchingView(child, matches);
            if (matchingView != nullptr) {
                return matchingView;
            }
        }
    }
    return nullptr;
}

const char* GetText(UIView& view)
{
    switch (view.GetViewType()) {
        case OHOS::UI_LABEL:
            return static_cast<OHOS::UILabel&>(view).GetText();
        case OHOS::UI_LABEL_BUTTON:
            return static_cast<OHOS::UILabelButton&>(view).GetText();
        case OHOS::UI_EDIT_TEXT:
            return static_cast<OHOS::UIEditText&>(view).GetText();
        default:
            return nullptr;
    }
}

bool MatchesType(const UIView& view, OH_UiTestViewType type)
{
    const auto nativeType = view.GetViewType();
    switch (type) {
        case OH_UI_VIEW_LABEL:
            return nativeType == OHOS::UI_LABEL;
        case OH_UI_VIEW_BUTTON:
            return nativeType == OHOS::UI_BUTTON || nativeType == OHOS::UI_LABEL_BUTTON;
        case OH_UI_VIEW_IMAGE:
            return nativeType == OHOS::UI_IMAGE_VIEW;
        case OH_UI_VIEW_VIEW_GROUP:
            return nativeType == OHOS::UI_VIEW_GROUP;
        case OH_UI_VIEW_EDIT_TEXT:
            return nativeType == OHOS::UI_EDIT_TEXT;
        case OH_UI_VIEW_ROOT:
            return nativeType == OHOS::UI_ROOT_VIEW;
        default:
            return false;
    }
}

Point GetCenter(const UIView& view)
{
    const auto rect = view.GetOrigRect();
    return {static_cast<int16_t>((static_cast<int32_t>(rect.GetLeft()) + rect.GetRight()) / 2),
            static_cast<int16_t>((static_cast<int32_t>(rect.GetTop()) + rect.GetBottom()) / 2)};
}

bool FitsPoint(int64_t x, int64_t y)
{
    constexpr auto min = std::numeric_limits<int16_t>::min();
    constexpr auto max = std::numeric_limits<int16_t>::max();
    return x >= min && x <= max && y >= min && y <= max;
}

int QueueDrag(const Point& start, const Point& end, uint32_t durationMs)
{
#if ENABLE_DEBUG
    if (start.x == end.x && start.y == end.y) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }
#if ENABLE_WINDOW
    auto* window = RootView::GetInstance()->GetBoundWindow();
    if (window == nullptr || window->GetWindowId() < 0 || window->GetWindowId() > std::numeric_limits<uint8_t>::max()) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }
#endif
    try {
        auto* injector = OHOS::EventInjector::GetInstance();
        if (!injector->RegisterEventInjector(OHOS::EventDataType::POINT_TYPE)) {
            return OH_UITEST_ERR_OUT_OF_MEMORY;
        }
#if ENABLE_WINDOW
        injector->SetWindowId(static_cast<uint8_t>(window->GetWindowId()));
#endif
        return injector->SetDragEvent(start, end, durationMs) ? OH_UITEST_ERR_OK : OH_UITEST_ERR_NOT_SUPPORTED;
    } catch (const std::bad_alloc&) {
        return OH_UITEST_ERR_OUT_OF_MEMORY;
    }
#else
    (void)start;
    (void)end;
    (void)durationMs;
    return OH_UITEST_ERR_NOT_SUPPORTED;
#endif
}

const char* GetTypeName(const UIView& view)
{
#if ENABLE_DEBUG
    const auto type = view.GetViewType();
    if (type < OHOS::UI_NUMBER_MAX) {
        return OHOS::VIEW_TYPE_STRING[type];
    }
#else
    (void)view;
#endif
    return nullptr;
}
} // namespace

UiTestViewHandle* OH_UiTest_FindById(const char* viewId)
{
    if (viewId == nullptr || *viewId == '\0') {
        return nullptr;
    }
    auto* root = RootView::GetInstance();
    const char* rootId = root->GetViewId();
    const bool matchesRoot = rootId != nullptr && std::strcmp(rootId, viewId) == 0;
    UIView* matchingView = matchesRoot ? root : root->GetChildById(viewId);
    return ViewHandles::GetInstance().GetHandle(matchingView);
}

UiTestViewHandle* OH_UiTest_FindByText(const char* text)
{
    if (text == nullptr || *text == '\0') {
        return nullptr;
    }
    auto* matchingView = FindMatchingView(RootView::GetInstance(), [text](UIView& view) {
        const char* viewText = GetText(view);
        return viewText != nullptr && std::strstr(viewText, text) != nullptr;
    });
    return ViewHandles::GetInstance().GetHandle(matchingView);
}

UiTestViewHandle* OH_UiTest_FindByType(OH_UiTestViewType type)
{
    auto* matchingView = FindMatchingView(
        RootView::GetInstance(), [type](const UIView& view) { return MatchesType(view, type); });
    return ViewHandles::GetInstance().GetHandle(matchingView);
}

int OH_UiTest_Click(UiTestViewHandle* handle)
{
    auto* view = ViewHandles::GetInstance().GetView(handle);
    if (view == nullptr) {
        return OH_UITEST_ERR_INVALID_HANDLE;
    }
    view->OnClickEvent(OHOS::ClickEvent(GetCenter(*view)));
    return OH_UITEST_ERR_OK;
}

int OH_UiTest_LongPress(UiTestViewHandle* handle, uint32_t durationMs)
{
    auto& handles = ViewHandles::GetInstance();
    if (handles.GetView(handle) == nullptr) {
        return OH_UITEST_ERR_INVALID_HANDLE;
    }
    if (durationMs == 0) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }
    const auto pressTime = OHOS::HALTick::GetInstance().GetTime();
    std::this_thread::sleep_for(std::chrono::milliseconds(durationMs));
    auto* view = handles.GetView(handle);
    if (view == nullptr) {
        return OH_UITEST_ERR_INVALID_HANDLE;
    }
    view->OnLongPressEvent(OHOS::LongPressEvent(GetCenter(*view), pressTime));
    return OH_UITEST_ERR_OK;
}

int OH_UiTest_Swipe(int32_t startX, int32_t startY, int32_t endX, int32_t endY, uint32_t durationMs)
{
    if (!FitsPoint(startX, startY) || !FitsPoint(endX, endY)) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }
    return QueueDrag({static_cast<int16_t>(startX), static_cast<int16_t>(startY)},
                     {static_cast<int16_t>(endX), static_cast<int16_t>(endY)}, durationMs);
}

int OH_UiTest_Drag(UiTestViewHandle* handle, int32_t dx, int32_t dy, uint32_t durationMs)
{
    auto* view = ViewHandles::GetInstance().GetView(handle);
    if (view == nullptr) {
        return OH_UITEST_ERR_INVALID_HANDLE;
    }
    const Point centerInWindow = GetCenter(*view);
    auto* rootView = RootView::GetInstance();
    UIView* touchableView = nullptr;
    UIView* targetView = nullptr;
    rootView->GetTargetView(centerInWindow, &touchableView, &targetView);
    while (touchableView != nullptr && touchableView->IsDragParentInstead()) {
        touchableView = touchableView->GetParent();
    }
    if (!view->IsDraggable() || touchableView != view) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }

    int32_t screenStartX = centerInWindow.x;
    int32_t screenStartY = centerInWindow.y;
#if ENABLE_WINDOW
    auto* window = rootView->GetBoundWindow();
    if (window == nullptr) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }
    screenStartX += window->GetRect().GetLeft();
    screenStartY += window->GetRect().GetTop();
#endif
    const int64_t screenEndX = static_cast<int64_t>(screenStartX) + dx;
    const int64_t screenEndY = static_cast<int64_t>(screenStartY) + dy;
    if (!FitsPoint(screenEndX, screenEndY)) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }
    return OH_UiTest_Swipe(screenStartX, screenStartY, static_cast<int32_t>(screenEndX),
                           static_cast<int32_t>(screenEndY), durationMs);
}

int OH_UiTest_InputText(UiTestViewHandle* handle, const char* text)
{
    auto* view = ViewHandles::GetInstance().GetView(handle);
    if (view == nullptr) {
        return OH_UITEST_ERR_INVALID_HANDLE;
    }
    if (text == nullptr || view->GetViewType() != OHOS::UI_EDIT_TEXT) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }
    try {
        static_cast<OHOS::UIEditText*>(view)->SetText(text);
    } catch (const std::range_error&) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    } catch (const std::bad_alloc&) {
        return OH_UITEST_ERR_OUT_OF_MEMORY;
    }
    return OH_UITEST_ERR_OK;
}

int OH_UiTest_GetProperty(UiTestViewHandle* handle, const char* key, char* value, uint32_t valueLen)
{
    auto* view = ViewHandles::GetInstance().GetView(handle);
    if (view == nullptr) {
        return OH_UITEST_ERR_INVALID_HANDLE;
    }
    if (key == nullptr || value == nullptr || valueLen == 0) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }
    const char* property = nullptr;
    char bounds[64];
    if (std::strcmp(key, "id") == 0) {
        property = view->GetViewId();
    } else if (std::strcmp(key, "text") == 0) {
        property = GetText(*view);
    } else if (std::strcmp(key, "type") == 0) {
        property = GetTypeName(*view);
    } else if (std::strcmp(key, "visible") == 0) {
        property = view->IsVisible() ? "true" : "false";
    } else if (std::strcmp(key, "bounds") == 0) {
        const auto rect = view->GetOrigRect();
        if (snprintf_s(bounds, sizeof(bounds), sizeof(bounds) - 1, "[%d,%d][%d,%d]",
                       rect.GetLeft(), rect.GetTop(), rect.GetRight(), rect.GetBottom()) < 0) {
            return OH_UITEST_ERR_NOT_SUPPORTED;
        }
        property = bounds;
    }
    if (property == nullptr) {
        return OH_UITEST_ERR_NOT_FOUND;
    }
    const auto size = std::strlen(property) + 1;
    if (size > valueLen) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }
    if (memcpy_s(value, valueLen, property, size) != EOK) {
        return OH_UITEST_ERR_NOT_SUPPORTED;
    }
    return OH_UITEST_ERR_OK;
}
