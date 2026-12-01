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
 * G-12/G-13 List C API implementation.
 *
 * Moved from oh_ui_view_capi.cpp (List section). Replaces private
 * handle-field access with OHOS::UiCapi::GetView/AdoptView + a local
 * native-type helper (AsList). Adds real behavior for the previously
 * stubbed SetDirection / SetScrollStateListener / SetAdapter (old 4-param)
 * and introduces SetOnScrollListener (G-12) + SetAdapterV2 (G-13).
 *
 * The LIST state slot is shared between the scroll listener and the
 * adapter bridge: the first setter to be called allocates a ListState
 * via SetState; subsequent setters reuse it. State teardown happens in
 * OH_UI_View_Delete: BeforeDelete detaches listeners and flushes item
 * views while the native UIList is still alive; the destructor releases
 * the bridge and listener objects after the native view is gone.
 */

#include "oh_ui_capi_internal.h"
#include "oh_ui_list_ext.h"

#include <components/ui_list.h>
#include <components/ui_view_group.h>
#include <components/abstract_adapter.h>
#include <animator/animator.h>
#include <new>

#include <cstddef>
#include <cstdint>

namespace OHOS {
namespace UiCapi {
namespace {

/* ===== Local native-type helper =====
 *
 * Replaces the main wrapper's SafeGetViewType for list-specific guards.
 * GetView already validates kind == VIEW and !deleting; we additionally
 * check GetViewType() == UI_LIST so a wrong-type handle is rejected
 * before any static_cast<UIList*>. No RTTI is used.
 */
UIList *AsList(const OH_UI_ViewHandle *handle)
{
    UIView *v = GetView(handle);
    if (v == nullptr) {
        return nullptr;
    }
    /* GetViewType() is a safe virtual on a real UIView (GetView validated
       kind == VIEW). Returns UI_NUMBER_MAX for non-UIView kinds, but
       GetView already rejected those. */
    if (v->GetViewType() != UI_LIST) {
        return nullptr;
    }
    return static_cast<UIList *>(v);
}

/* ===== Scroll state mapping =====
 *
 * D ABI: 0=idle, 1=drag, 2=fling.
 * Framework ListScrollListener only has STOP(0)/MOVE(1). We derive the
 * three states from the framework signals:
 * - OnScrollStart (STOP->MOVE)         => drag(1)
 * - OnScrollEnd (MOVE->STOP)           => idle(0)
 * - Drag end with animator still MOVE  => fling(2)  [detected via the
 *   drag-chain listener registered on the list view, which fires after
 *   UIList::OnDragEndEvent; if the listener's state is still MOVE at
 *   that point, DragThrowAnimator started a fling]
 */
constexpr int32_t LIST_SCROLL_STATE_IDLE = 0;
constexpr int32_t LIST_SCROLL_STATE_DRAG = 1;
constexpr int32_t LIST_SCROLL_STATE_FLING = 2;

/* ===== Shared scroll listener =====
 *
 * One ListScrollListener subclass dispatches to both the legacy
 * OH_UI_OnScrollCallback (state 0/1/2) and the new
 * OH_UI_OnListScrollCallback (TOP/BOTTOM/END). Either or both may be
 * NULL. The listener is owned by ListState; the framework holds a raw
 * pointer to it via UIList::SetScrollStateListener.
 */
class CapiListScrollListener : public ListScrollListener {
public:
    CapiListScrollListener() = default;
    ~CapiListScrollListener() override = default;

    /* Called by the framework when scrolling starts (state STOP->MOVE). */
    void OnScrollStart(int16_t index, UIView *view) override
    {
        (void)index;
        (void)view;
        /* Framework just transitioned to MOVE: this is a drag start. */
        DispatchState(LIST_SCROLL_STATE_DRAG);
    }

    /* Called by the framework when scrolling ends (state MOVE->STOP),
     * either from OnDragEndEvent (no fling) or StopAnimator (fling end). */
    void OnScrollEnd(int16_t index, UIView *view) override
    {
        /* For the event callback, END carries the select-position index. */
        DispatchEvent(OH_UI_LIST_SCROLL_END, index);
        /* State returns to idle regardless of whether we were in drag or
         * fling. */
        DispatchState(LIST_SCROLL_STATE_IDLE);
    }

    void OnScrollTop(int16_t index, UIView *view) override
    {
        (void)view;
        DispatchEvent(OH_UI_LIST_SCROLL_TOP, index);
    }

    void OnScrollBottom(int16_t index, UIView *view) override
    {
        (void)view;
        DispatchEvent(OH_UI_LIST_SCROLL_BOTTOM, index);
    }

    void OnItemSelected(int16_t index, UIView *view) override
    {
        /* Not exposed by either D callback; intentionally ignored. */
        (void)index;
        (void)view;
    }

    /* --- Callback slots (set by the D API setters) --- */
    OH_UI_OnScrollCallback stateCb = nullptr;
    OH_UI_OnListScrollCallback eventCb = nullptr;
    /* Borrowed list handle for dispatch. Set once at registration time. */
    OH_UI_ViewHandle *handle = nullptr;
    /* Tracks the last dispatched state for deduplication. Initialized
     * to idle so the first drag dispatch always fires. */
    int32_t lastState_ = LIST_SCROLL_STATE_IDLE;

    /* Transition to fling state. Called by the drag-chain listener when
     * it detects that DragThrowAnimator started (drag ended but the
     * framework's MOVE state persists). Idempotent: only transitions
     * from drag->fling; no-op if already idle/fling. */
    void TransitionToFling()
    {
        /* Only transition if we're currently in drag state. After
         * OnScrollEnd (idle) or a prior TransitionToFling (fling), this
         * is a no-op. This guards against duplicate drag-end dispatch. */
        if (lastState_ != LIST_SCROLL_STATE_DRAG) {
            return;
        }
        DispatchState(LIST_SCROLL_STATE_FLING);
    }

private:
    /* Dispatches a state change to the D state callback. Re-entrancy
     * guarded: if the handle is being deleted (GetView returns nullptr),
     * the dispatch is skipped to avoid handing a half-deleted handle to
     * the app. Deduplicated: if the new state equals the last dispatched
     * state, the dispatch is skipped (prevents duplicate idle/drag/fling
     * reports from framework edge cases). */
    void DispatchState(int32_t state)
    {
        if (stateCb == nullptr) {
            return;
        }
        if (GetView(handle) == nullptr) {
            return;
        }
        if (state == lastState_) {
            return;
        }
        lastState_ = state;
        stateCb(handle, state);
    }

    /* Dispatches a position event to the D event callback. Same guard. */
    void DispatchEvent(OH_UI_ListScrollEvent event, int32_t index)
    {
        if (eventCb == nullptr) {
            return;
        }
        if (GetView(handle) == nullptr) {
            return;
        }
        eventCb(handle, event, index);
    }
};

/* ===== Drag-chain listener for fling detection =====
 *
 * Registered on the list view via SetOnDragListener. The framework calls
 * UIView::OnDragEndEvent at the end of UIList::OnDragEndEvent's override,
 * which is AFTER DragThrowAnimator may have started a fling animator. At
 * that point, if the scroll listener's state is still MOVE, a fling has
 * begun (no OnScrollEnd was fired for the drag end).
 *
 * This listener chains to any previously-installed drag listener (saved
 * at install time) so user-level OH_UI_View_SetOnDragListener callbacks
 * still fire. If the user replaces our chain later, we restore their
 * listener on teardown only if our chain is still installed.
 */
class CapiListDragChainListener : public UIView::OnDragListener {
public:
    CapiListDragChainListener(CapiListScrollListener *scroll, UIView::OnDragListener *chained)
        : scroll_(scroll), chained_(chained)
    {
    }

    bool OnDragStart(UIView &view, const DragEvent &event) override
    {
        if (chained_ != nullptr) {
            return chained_->OnDragStart(view, event);
        }
        return false;
    }

    bool OnDrag(UIView &view, const DragEvent &event) override
    {
        if (chained_ != nullptr) {
            return chained_->OnDrag(view, event);
        }
        return false;
    }

    bool OnDragEnd(UIView &view, const DragEvent &event) override
    {
        /* After UIList::OnDragEndEvent: if the scroll listener is still
         * in MOVE state, DragThrowAnimator started a fling. */
        if (scroll_ != nullptr) {
            if (scroll_->GetScrollState() == ListScrollListener::SCROLL_STATE_MOVE) {
                scroll_->TransitionToFling();
            }
        }
        if (chained_ != nullptr) {
            return chained_->OnDragEnd(view, event);
        }
        return false;
    }

    UIView::OnDragListener *Chained() const { return chained_; }

private:
    CapiListScrollListener *scroll_;
    UIView::OnDragListener *chained_;
};

/* ===== Adapter bridge =====
 *
 * Bridges C callback structs (old 4-param or V2) to the framework's
 * AbstractAdapter recycler. The bridge OWNS every item view handed out
 * through getView: item views are released only through the bridge
 * (DeleteView) or through the ListState::BeforeDelete flush.
 */

struct ListItemOwner {
    UIView *view;            /* raw framework view handed to the recycler */
    OH_UI_ViewHandle *handle; /* wrapper record owning the view */
};

struct ListAdapterCtx {
    bool isV2;
    /* V2 callbacks (borrowed by the ctx; the ctx is owned by ListState) */
    const OH_UI_ListAdapterV2 *v2Cbs;
    /* Old-style callbacks + userData */
    OH_UI_AdapterGetItemCallback oldGetItem;
    OH_UI_AdapterGetCountCallback oldGetCount;
    void *oldUserData;
    /* Borrowed list handle (for V2 callbacks that take the list) */
    OH_UI_ViewHandle *listHandle;
    /* Bridge (owned by ctx; framework holds a raw pointer via SetAdapter) */
    class ListAdapterBridge *bridge;
    /* Every handed-out view (active + scrap), for ownership tracking. */
    ListItemOwner *items;
    uint16_t count;
    uint16_t cap;
};

class ListAdapterBridge : public AbstractAdapter {
public:
    ListAdapterBridge(UIList *list, ListAdapterCtx *ctx) : list_(list), ctx_(ctx) {}

    ~ListAdapterBridge() override
    {
        /* The native UIList is already destroyed by the time this
         * destructor runs (ListState destructor runs after
         * OH_UI_View_Delete deletes the native view). The tracking
         * array has been flushed by BeforeDelete. Nothing to do here
         * except rely on the ctx destructor to free the items array. */
    }

    uint16_t GetCount() override
    {
        if (ctx_->isV2) {
            if (ctx_->v2Cbs == nullptr || ctx_->v2Cbs->getCount == nullptr) {
                return 0;
            }
            return ctx_->v2Cbs->getCount(ctx_->listHandle);
        }
        if (ctx_->oldGetCount == nullptr) {
            return 0;
        }
        int32 n = ctx_->oldGetCount(ctx_->oldUserData);
        if (n <= 0) {
            return 0;
        }
        if (n > 0xFFFF) {
            return 0xFFFF;
        }
        return static_cast<uint16_t>(n);
    }

    UIView *GetView(UIView *inView, int16_t index) override
    {
        if (ctx_->isV2) {
            return GetViewV2(inView, index);
        }
        return GetViewOld(inView, index);
    }

    void DeleteView(UIView *&view) override
    {
        if (view == nullptr) {
            return;
        }
        OH_UI_ViewHandle *rec = FindHandle(view);
        Unregister(view);
        /* releaseView callback (V2 only): lets the app free per-item
         * state before the wrapper tears down the view. */
        if (ctx_->isV2 && ctx_->v2Cbs != nullptr && ctx_->v2Cbs->releaseView != nullptr && rec != nullptr) {
            ctx_->v2Cbs->releaseView(ctx_->listHandle, rec);
        }
        if (rec != nullptr) {
            /* Full wrapper teardown of the item. Safe to call from any
             * context; OH_UI_View_Delete handles re-entrancy via the
             * deleting flag. */
            OH_UI_View_Delete(rec);
        } else {
            /* Foreign view (not handed out by us): plain C++ teardown. */
            delete view;
        }
        view = nullptr;
    }

    int16_t GetItemHeightWithMargin(int16_t index) override
    {
        if (ctx_->isV2 && ctx_->v2Cbs != nullptr && ctx_->v2Cbs->getItemHeight != nullptr) {
            int32 h = ctx_->v2Cbs->getItemHeight(ctx_->listHandle, index);
            if (h < 0) {
                return 0;
            }
            if (h > 0x7FFF) {
                return 0x7FFF;
            }
            return static_cast<int16_t>(h);
        }
        return AbstractAdapter::GetItemHeightWithMargin(index);
    }

    int16_t GetItemWidthWithMargin(int16_t index) override
    {
        if (ctx_->isV2 && ctx_->v2Cbs != nullptr && ctx_->v2Cbs->getItemWidth != nullptr) {
            int32 w = ctx_->v2Cbs->getItemWidth(ctx_->listHandle, index);
            if (w < 0) {
                return 0;
            }
            if (w > 0x7FFF) {
                return 0x7FFF;
            }
            return static_cast<int16_t>(w);
        }
        return AbstractAdapter::GetItemWidthWithMargin(index);
    }

    /* Flush all tracked items (list teardown path). Called by
     * ListState::BeforeDelete BEFORE the native UIList is destroyed.
     * For each tracked item: call releaseView (V2), then
     * OH_UI_View_Delete. After flush, the framework's UIList destructor
     * and Recycle destructor see empty children/scrap lists. */
    void FlushAll()
    {
        for (uint16_t i = 0; i < ctx_->count; i++) {
            OH_UI_ViewHandle *rec = ctx_->items[i].handle;
            if (rec != nullptr) {
                if (ctx_->isV2 && ctx_->v2Cbs != nullptr && ctx_->v2Cbs->releaseView != nullptr) {
                    ctx_->v2Cbs->releaseView(ctx_->listHandle, rec);
                }
                OH_UI_View_Delete(rec);
            }
            ctx_->items[i].view = nullptr;
            ctx_->items[i].handle = nullptr;
        }
        ctx_->count = 0;
    }

private:
    /* V2 path: honor the reusable contract. */
    UIView *GetViewV2(UIView *inView, int16_t index)
    {
        if (ctx_->v2Cbs == nullptr || ctx_->v2Cbs->getView == nullptr) {
            return nullptr;
        }
        OH_UI_ViewHandle *reusableHandle = nullptr;
        if (inView != nullptr) {
            reusableHandle = FindHandle(inView);
            if (reusableHandle == nullptr) {
                /* Unknown scrap view (not handed out by us). Refuse to
                 * avoid operating on a foreign view. */
                return nullptr;
            }
        }
        OH_UI_ViewHandle *h = ctx_->v2Cbs->getView(ctx_->listHandle, reusableHandle, index);
        UIView *out = ValidateAndExtract(h);
        if (out == nullptr) {
            return nullptr;
        }
        if (inView != nullptr && out != inView) {
            /* Contract violation: app returned a different handle. We
             * release the offered reusable and accept the new view so
             * the scroll continues (returning non-null triggers the
             * framework's scrapView_.PopBack, removing the dangling
             * pointer). */
            DeleteView(inView);
            /* DeleteView set inView to nullptr via the reference; the
             * framework's local copy is unaffected but PopBack will
             * safely remove the (now dangling) node. */
        }
        Register(h, out);
        return out;
    }

    /* Old 4-param path: no reusable concept. Every fill creates a new
     * view; offered scrap views are released. */
    UIView *GetViewOld(UIView *inView, int16_t index)
    {
        if (ctx_->oldGetItem == nullptr) {
            return nullptr;
        }
        if (inView != nullptr) {
            /* The old adapter has no refill API; release the offered
             * scrap and create a fresh view for this index. */
            DeleteView(inView);
        }
        OH_UI_ViewHandle *h = ctx_->oldGetItem(index, ctx_->oldUserData);
        UIView *out = ValidateAndExtract(h);
        if (out == nullptr) {
            return nullptr;
        }
        Register(h, out);
        return out;
    }

    /* Validates a handle returned by the app's callback and extracts
     * the raw UIView. Returns nullptr for invalid/deleted/wrong-kind
     * handles. The handle must wrap a real UIView (GetView checks
     * kind == VIEW and !deleting). Qualified to avoid shadowing by
     * the bridge's own GetView override. */
    UIView *ValidateAndExtract(OH_UI_ViewHandle *h)
    {
        UIView *v = OHOS::UiCapi::GetView(h);
        return v;
    }

    void Register(OH_UI_ViewHandle *handle, UIView *view)
    {
        /* Skip if already tracked (refill returns the same handle). */
        for (uint16_t i = 0; i < ctx_->count; i++) {
            if (ctx_->items[i].handle == handle) {
                ctx_->items[i].view = view;
                return;
            }
        }
        if (ctx_->count >= ctx_->cap) {
            uint16_t newCap = (ctx_->cap == 0) ? 8 : static_cast<uint16_t>(ctx_->cap * 2);
            ListItemOwner *grown = new (std::nothrow) ListItemOwner[newCap];
            if (grown == nullptr) {
                return; /* leak the view's tracking rather than crashing */
            }
            for (uint16_t i = 0; i < ctx_->count; i++) {
                grown[i] = ctx_->items[i];
            }
            delete[] ctx_->items;
            ctx_->items = grown;
            ctx_->cap = newCap;
        }
        ctx_->items[ctx_->count].view = view;
        ctx_->items[ctx_->count].handle = handle;
        ctx_->count++;
    }

    void Unregister(UIView *view)
    {
        for (uint16_t i = 0; i < ctx_->count; i++) {
            if (ctx_->items[i].view == view) {
                /* Swap with last to keep the array compact. */
                ctx_->items[i] = ctx_->items[static_cast<uint16_t>(ctx_->count - 1)];
                ctx_->items[static_cast<uint16_t>(ctx_->count - 1)].view = nullptr;
                ctx_->items[static_cast<uint16_t>(ctx_->count - 1)].handle = nullptr;
                ctx_->count--;
                return;
            }
        }
    }

    OH_UI_ViewHandle *FindHandle(UIView *view) const
    {
        for (uint16_t i = 0; i < ctx_->count; i++) {
            if (ctx_->items[i].view == view) {
                return ctx_->items[i].handle;
            }
        }
        return nullptr;
    }

    UIList *list_;
    ListAdapterCtx *ctx_;
};

/* ===== LIST slot state =====
 *
 * Holds the shared scroll listener and the adapter bridge. Allocated
 * once per list handle (on first setter call), registered via SetState
 * in the LIST slot. Released by OH_UI_View_Delete.
 */
class ListState : public ViewState {
public:
    ListState() = default;
    ~ListState() override
    {
        /* Native UIList is already destroyed (View_Delete deletes it
         * before running state destructors). Release our owned objects. */
        if (dragChain_ != nullptr) {
            delete dragChain_;
            dragChain_ = nullptr;
        }
        if (scrollListener_ != nullptr) {
            delete scrollListener_;
            scrollListener_ = nullptr;
        }
        if (adapterCtx_ != nullptr) {
            /* FlushAll ran in BeforeDelete; ctx->items is now empty but
             * the array itself still needs freeing. */
            delete adapterCtx_->bridge;
            delete[] adapterCtx_->items;
            delete adapterCtx_;
            adapterCtx_ = nullptr;
        }
    }

    void BeforeDelete() override
    {
        /* Called BEFORE the native UIList is destroyed. Detach our
         * listeners so the framework doesn't fire callbacks during
         * teardown, then flush all adapter-owned item views. */
        detaching_ = true;
        if (list_ != nullptr) {
            /* Detach scroll listener (only if ours is still installed). */
            if (scrollListener_ != nullptr) {
                list_->SetScrollStateListener(nullptr);
            }
            /* Restore any user drag listener we chained over. */
            if (dragChain_ != nullptr && savedDragListener_ != nullptr) {
                /* Only restore if our chain is still the installed one. */
                if (list_->GetOnDragListener() == dragChain_) {
                    list_->SetOnDragListener(savedDragListener_);
                }
                savedDragListener_ = nullptr;
            } else if (dragChain_ != nullptr && savedDragListener_ == nullptr) {
                /* We installed the chain with no prior user listener; clear
                 * it so the framework doesn't call back into a dead object. */
                if (list_->GetOnDragListener() == dragChain_) {
                    list_->SetOnDragListener(nullptr);
                }
            }
            /* Flush adapter items BEFORE the native view is destroyed.
             * RemoveAll detaches active children (without deleting) and
             * clears the scrap list (without deleting its entries). We
             * then delete each tracked item via the bridge's flush,
             * which calls releaseView + OH_UI_View_Delete. */
            if (adapterCtx_ != nullptr && adapterCtx_->bridge != nullptr) {
                list_->RemoveAll();
                adapterCtx_->bridge->FlushAll();
            }
        }
    }

    /* Borrowed pointers set at allocation time. */
    UIList *list_ = nullptr;
    OH_UI_ViewHandle *handle_ = nullptr;

    /* Scroll listener (shared for state + event callbacks). */
    CapiListScrollListener *scrollListener_ = nullptr;
    /* Drag-chain listener for fling detection (installed on the list
     * view only when the state callback is bound). */
    CapiListDragChainListener *dragChain_ = nullptr;
    UIView::OnDragListener *savedDragListener_ = nullptr;

    /* Adapter bridge (null if no adapter bound). */
    ListAdapterCtx *adapterCtx_ = nullptr;

    /* Re-entrancy guard: set in BeforeDelete to stop callback dispatch. */
    bool detaching_ = false;
};

/* Lazily allocates the LIST state for a list handle. Returns the
 * existing state if already present, or nullptr if the handle is not a
 * live list. On first allocation, records the borrowed list/handle
 * pointers for later use. */
ListState *GetOrCreateListState(OH_UI_ViewHandle *handle)
{
    UIList *list = AsList(handle);
    if (list == nullptr) {
        return nullptr;
    }
    ViewState *existing = GetState(handle, StateSlot::LIST);
    if (existing != nullptr) {
        return static_cast<ListState *>(existing);
    }
    auto *state = new (std::nothrow) ListState();
    if (state == nullptr) {
        return nullptr;
    }
    state->list_ = list;
    state->handle_ = handle;
    if (!SetState(handle, StateSlot::LIST, state)) {
        /* Slot already occupied (race or re-entry): free and reuse the
         * existing state. */
        delete state;
        existing = GetState(handle, StateSlot::LIST);
        return existing != nullptr ? static_cast<ListState *>(existing) : nullptr;
    }
    return state;
}

/* Returns the existing LIST state or nullptr. Does NOT allocate. */
ListState *GetListState(OH_UI_ViewHandle *handle)
{
    ViewState *existing = GetState(handle, StateSlot::LIST);
    return existing != nullptr ? static_cast<ListState *>(existing) : nullptr;
}

} // namespace
} // namespace UiCapi
} // namespace OHOS

namespace {
class CapiList : public OHOS::UIList {
public:
    ~CapiList() override
    {
        // Static items remain owned by their C API handles.
        OHOS::UIViewGroup::RemoveAll();
    }
};
} // namespace

/* ===== List operations =====
 *
 * All OH_UI_List_* functions. Moved from oh_ui_view_capi.cpp with
 * GetView/AdoptView/AsList replacing direct handle-field access, plus
 * real behavior for the previously-stubbed setters.
 */

OH_UI_ViewHandle *OH_UI_List_Create(void)
{
    OHOS::UIList *list = new (std::nothrow) CapiList();
    if (list == nullptr) {
        return nullptr;
    }
    /* AdoptView wraps the view in a new handle and takes ownership.
     * On allocation failure it deletes the view. */
    return OHOS::UiCapi::AdoptView(list);
}

OH_UI_ErrCode OH_UI_List_SetDirection(OH_UI_ViewHandle *list, OH_UI_FlexDirection direction)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Map D's FlexDirection (which includes REVERSE variants) to the
     * framework's HORIZONTAL(0)/VERTICAL(1). The framework's UIList
     * does not support reverse scrolling; REVERSE values map to their
     * non-reverse equivalents. Values outside 0..3 are rejected. */
    uint8_t nativeDir;
    switch (direction) {
        case OH_UI_FLEX_DIRECTION_ROW:
        case OH_UI_FLEX_DIRECTION_ROW_REVERSE:
            nativeDir = OHOS::UIAbstractScroll::HORIZONTAL;
            break;
        case OH_UI_FLEX_DIRECTION_COLUMN:
        case OH_UI_FLEX_DIRECTION_COLUMN_REVERSE:
            nativeDir = OHOS::UIAbstractScroll::VERTICAL;
            break;
        default:
            return OH_UI_ERR_INVALID_PARAM;
    }
    l->SetDirection(nativeDir);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_AddItem(OH_UI_ViewHandle *list, OH_UI_ViewHandle *item)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Item must be a live view handle (any UIView kind except ROOT, to
     * match the reference's guard). */
    OHOS::UIView *child = OHOS::UiCapi::GetView(item);
    if (child == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Adapter-bound lists own their items: reject static AddItem. */
    OHOS::UiCapi::ListState *state = OHOS::UiCapi::GetListState(list);
    if (state != nullptr && state->adapterCtx_ != nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* UIList inherits UIViewGroup::Add which appends to children. */
    static_cast<OHOS::UIViewGroup *>(l)->Add(child);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_SetAdapter(OH_UI_ViewHandle *list,
    OH_UI_AdapterGetItemCallback getItem, OH_UI_AdapterGetCountCallback getCount, void *userData)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Mandatory callbacks. */
    if (getItem == nullptr || getCount == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UiCapi::ListState *state = OHOS::UiCapi::GetOrCreateListState(list);
    if (state == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* One adapter per list (old or V2). */
    if (state->adapterCtx_ != nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto *ctx = new (std::nothrow) OHOS::UiCapi::ListAdapterCtx();
    if (ctx == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    ctx->isV2 = false;
    ctx->v2Cbs = nullptr;
    ctx->oldGetItem = getItem;
    ctx->oldGetCount = getCount;
    ctx->oldUserData = userData;
    ctx->listHandle = list;
    ctx->bridge = nullptr;
    ctx->items = nullptr;
    ctx->count = 0;
    ctx->cap = 0;
    auto *bridge = new (std::nothrow) OHOS::UiCapi::ListAdapterBridge(l, ctx);
    if (bridge == nullptr) {
        delete ctx;
        return OH_UI_ERR_INVALID_PARAM;
    }
    ctx->bridge = bridge;
    state->adapterCtx_ = ctx;
    /* Binding the adapter initializes the recycler; the framework fills
     * the viewport synchronously from SetAdapter. */
    l->SetAdapter(bridge);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_ScrollTo(OH_UI_ViewHandle *list, int32 index)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (index < 0 || index > 0xFFFF) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    l->ScrollTo(static_cast<uint16_t>(index));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_ScrollBy(OH_UI_ViewHandle *list, int32 offsetX, int32 offsetY)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Pick the offset along the list's scroll axis. The framework's
     * ScrollBy takes a single distance and dispatches by direction. */
    int32 distance;
    if (l->GetDirection() == OHOS::UIAbstractScroll::HORIZONTAL) {
        distance = offsetX;
    } else {
        distance = offsetY;
    }
    /* Clamp to int16_t range; out-of-range values are rejected. */
    if (distance < -0x8000 || distance > 0x7FFF) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    l->ScrollBy(static_cast<int16_t>(distance));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_SetLoopState(OH_UI_ViewHandle *list, boolean loop)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    l->SetLoopState(loop);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_SetSelectPosition(OH_UI_ViewHandle *list, int32 position)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (position < 0 || position > 0xFFFF) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    l->SetSelectPosition(static_cast<uint16_t>(position));
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_RemoveAll(OH_UI_ViewHandle *list)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* RemoveAll detaches active children and clears the scrap list.
     * For adapter-bound lists, the adapter items are owned by the
     * bridge; RemoveAll detaches them but does NOT delete them. The
     * app should not call this on an adapter-bound list (use
     * OH_UI_View_Delete to tear down). */
    l->RemoveAll();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_SetScrollStateListener(OH_UI_ViewHandle *list, OH_UI_OnScrollCallback callback)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UiCapi::ListState *state = OHOS::UiCapi::GetOrCreateListState(list);
    if (state == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Ensure the shared scroll listener exists (created once, reused by
     * both SetScrollStateListener and SetOnScrollListener). */
    if (state->scrollListener_ == nullptr) {
        auto *sl = new (std::nothrow) OHOS::UiCapi::CapiListScrollListener();
        if (sl == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        sl->handle = list;
        state->scrollListener_ = sl;
        l->SetScrollStateListener(sl);
    }
    /* Install the drag-chain listener for fling detection when the state
     * callback is first bound. The chain saves any user-installed drag
     * listener so it still fires. Not re-installed on re-bind. */
    if (callback != nullptr && state->dragChain_ == nullptr) {
        OHOS::UIView::OnDragListener *prior = l->GetOnDragListener();
        auto *chain = new (std::nothrow) OHOS::UiCapi::CapiListDragChainListener(state->scrollListener_, prior);
        if (chain != nullptr) {
            state->dragChain_ = chain;
            state->savedDragListener_ = prior;
            l->SetOnDragListener(chain);
        }
    }
    /* Replace the state callback slot (idempotent; NULL unbinds). */
    state->scrollListener_->stateCb = callback;
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_RefreshList(OH_UI_ViewHandle *list)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    l->RefreshList();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_EnableAutoAlign(OH_UI_ViewHandle *list, boolean enable)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    l->EnableAutoAlign(enable);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_SetAutoAlignTime(OH_UI_ViewHandle *list, uint16 timeMs)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    l->SetAutoAlignTime(timeMs);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_SetXScrollBarVisible(OH_UI_ViewHandle *list, boolean visible)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    l->SetXScrollBarVisible(visible);
    l->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_SetYScrollBarVisible(OH_UI_ViewHandle *list, boolean visible)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    l->SetYScrollBarVisible(visible);
    l->Invalidate();
    return OH_UI_ERR_OK;
}

/* ===== G-12: SetOnScrollListener ===== */

OH_UI_ErrCode OH_UI_List_SetOnScrollListener(OH_UI_ViewHandle *list, OH_UI_OnListScrollCallback cb)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UiCapi::ListState *state = OHOS::UiCapi::GetOrCreateListState(list);
    if (state == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* Ensure the shared scroll listener exists (same object as the
     * state-callback listener; both coexist). */
    if (state->scrollListener_ == nullptr) {
        auto *sl = new (std::nothrow) OHOS::UiCapi::CapiListScrollListener();
        if (sl == nullptr) {
            return OH_UI_ERR_INVALID_PARAM;
        }
        sl->handle = list;
        state->scrollListener_ = sl;
        l->SetScrollStateListener(sl);
    }
    /* Replace the event callback slot (idempotent; NULL unbinds). */
    state->scrollListener_->eventCb = cb;
    return OH_UI_ERR_OK;
}

/* ===== G-13: SetAdapterV2 ===== */

OH_UI_ErrCode OH_UI_List_SetAdapterV2(OH_UI_ViewHandle *list, const OH_UI_ListAdapterV2 *adapter)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    if (adapter == nullptr || adapter->getCount == nullptr || adapter->getView == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::UiCapi::ListState *state = OHOS::UiCapi::GetOrCreateListState(list);
    if (state == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    /* One adapter per list (old or V2). */
    if (state->adapterCtx_ != nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    auto *ctx = new (std::nothrow) OHOS::UiCapi::ListAdapterCtx();
    if (ctx == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    ctx->isV2 = true;
    ctx->v2Cbs = adapter; /* borrowed for the list's lifetime */
    ctx->oldGetItem = nullptr;
    ctx->oldGetCount = nullptr;
    ctx->oldUserData = nullptr;
    ctx->listHandle = list;
    ctx->bridge = nullptr;
    ctx->items = nullptr;
    ctx->count = 0;
    ctx->cap = 0;
    auto *bridge = new (std::nothrow) OHOS::UiCapi::ListAdapterBridge(l, ctx);
    if (bridge == nullptr) {
        delete ctx;
        return OH_UI_ERR_INVALID_PARAM;
    }
    ctx->bridge = bridge;
    state->adapterCtx_ = ctx;
    l->SetAdapter(bridge);
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_SetScrollBarSide(OH_UI_ViewHandle *list, OH_UI_ScrollBarSide side)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr) {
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
    l->SetScrollBarSide(nativeSide);
    l->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_SetScrollBarCenter(OH_UI_ViewHandle *list, int32 x, int32 y)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr || x < INT16_MIN || x > INT16_MAX || y < INT16_MIN || y > INT16_MAX) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    OHOS::Point center;
    center.x = static_cast<int16_t>(x);
    center.y = static_cast<int16_t>(y);
    l->SetScrollBarCenter(center);
    l->Invalidate();
    return OH_UI_ERR_OK;
}

OH_UI_ErrCode OH_UI_List_GetScrollBarWidth(OH_UI_ViewHandle *list, uint32 *width)
{
    OHOS::UIList *l = OHOS::UiCapi::AsList(list);
    if (l == nullptr || width == nullptr) {
        return OH_UI_ERR_INVALID_PARAM;
    }
    *width = l->GetCapiScrollBarWidth();
    return OH_UI_ERR_OK;
}
