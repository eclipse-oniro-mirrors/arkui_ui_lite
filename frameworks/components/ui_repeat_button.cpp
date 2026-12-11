/*
 * Copyright (c) 2020-2021 Huawei Device Co., Ltd.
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

#include "components/ui_repeat_button.h"
#include "components/ui_button.h"
#include "common/task.h"
#include "common/task_manager.h"
#include "hal_tick.h"

namespace OHOS {
UIRepeatButton* UIRepeatButton::repeatButton_ = nullptr;

namespace {
/**
 * @brief Drives the repeat ticks of the repeat button that is currently held.
 *
 * The dispatcher is a plain Task polled by the TaskManager (period 0 means it
 * is checked on every TaskManager::TaskHandler pass) and it is registered
 * once and never removed afterwards, so the task list can never be mutated
 * while the TaskManager iterates it. Only one button can be held at a time
 * (the pointer input device tracks a single touch target), hence the single
 * active pointer. The click listener invoked from Callback() may destroy the
 * button; the destructor clears the active pointer and Callback() never
 * touches the button again after HandleTickEvent() returns.
 */
class RepeatTickDispatcher final : public Task {
public:
    static RepeatTickDispatcher& GetInstance()
    {
        static RepeatTickDispatcher instance;
        return instance;
    }

    void Start(UIRepeatButton* button)
    {
        active_ = button;
        lastTick_ = HALTick::GetInstance().GetTime();
        if (!registered_) {
            registered_ = true;
            Init();
        }
    }

    void Stop(UIRepeatButton* button)
    {
        if (active_ == button) {
            active_ = nullptr;
        }
    }

    void Callback() override
    {
        UIRepeatButton* button = active_;
        if (button == nullptr) {
            return;
        }
        uint32_t now = HALTick::GetInstance().GetTime();
        if ((now - lastTick_) < button->GetInterval()) {
            return;
        }
        lastTick_ = now;
        button->HandleTickEvent();
        /* The listener may destroy the button here; its destructor has
         * cleared the active pointer, so nothing may touch the button
         * after this point. */
    }

private:
    RepeatTickDispatcher() : Task(0) {}

    UIRepeatButton* active_ = nullptr;
    uint32_t lastTick_ = 0;
    bool registered_ = false;
};

/* Created lazily on the first long press, so applications that never use a
 * repeat button never pay for the extra task. */
RepeatTickDispatcher* g_repeatDispatcher = nullptr;

void StartRepeatTick(UIRepeatButton* button)
{
    if (g_repeatDispatcher == nullptr) {
        g_repeatDispatcher = &RepeatTickDispatcher::GetInstance();
    }
    g_repeatDispatcher->Start(button);
}

void StopRepeatTick(UIRepeatButton* button)
{
    if (g_repeatDispatcher != nullptr) {
        g_repeatDispatcher->Stop(button);
    }
}
}

/** default tick interval 200ms. */
UIRepeatButton::UIRepeatButton() : ticksInterval_(200), event_({ 0, 0 }),
    longPressed_(false), timerRepeatID_(0) {}

UIRepeatButton::~UIRepeatButton()
{
    /* The button may be destroyed while a repeat is in flight (for example
     * when the click listener removes the view). Detach it from the
     * dispatcher so no tick can ever reach the freed object. */
    StopRepeatTick(this);
    if (repeatButton_ == this) {
        repeatButton_ = nullptr;
    }
}

void UIRepeatButton::OnDraw(BufferInfo& gfxDstBuffer, const Rect& invalidatedArea)
{
    UIButton::OnDraw(gfxDstBuffer, invalidatedArea);
}

bool UIRepeatButton::OnReleaseEvent(const ReleaseEvent& event)
{
    if (longPressed_ && (timerRepeatID_ != 0)) {
        longPressed_ = false;
        timerRepeatID_ = 0;
        StopRepeatTick(this);
    }
    return UIButton::OnReleaseEvent(event);
}

bool UIRepeatButton::OnCancelEvent(const CancelEvent& event)
{
    /* The finger moved off the button or a drag started. The pointer input
     * device does not deliver a release event after a cancel, so stop the
     * repeat here or the ticks would run forever. */
    if (longPressed_ && (timerRepeatID_ != 0)) {
        longPressed_ = false;
        timerRepeatID_ = 0;
        StopRepeatTick(this);
    }
    return UIButton::OnCancelEvent(event);
}

bool UIRepeatButton::OnClickEvent(const ClickEvent& event)
{
    SetEvent(event);
    return UIButton::OnClickEvent(event);
}

void UIRepeatButton::HandleTickEvent()
{
    UIButton::OnClickEvent(event_);
}

bool UIRepeatButton::OnLongPressEvent(const LongPressEvent& event)
{
    longPressed_ = true;
    timerRepeatID_ = 1;
    repeatButton_ = this;
    /* Make the repeated clicks carry the press point; event_ would
     * otherwise stay at its default (0, 0) until the first real click. */
    SetEvent(ClickEvent(event.GetCurrentPos()));
    StartRepeatTick(this);
    return UIButton::OnLongPressEvent(event);
}

void UIRepeatButton::SetEvent(const ClickEvent& event)
{
    event_ = event;
}
} // namespace OHOS
