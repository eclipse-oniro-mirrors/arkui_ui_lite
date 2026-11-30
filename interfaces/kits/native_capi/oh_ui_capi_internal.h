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

#ifndef OH_UI_CAPI_INTERNAL_H
#define OH_UI_CAPI_INTERNAL_H

#include "oh_ui_view.h"
#include <components/ui_view.h>

namespace OHOS {
namespace UiCapi {

enum class StateSlot : unsigned { EVENTS, ANIMATION, WIDGET, LIST, MEDIA, IMAGE, COUNT };

class ViewState {
public:
    virtual ~ViewState() = default;
    virtual void BeforeDelete() {}
};

UIView *GetView(const OH_UI_ViewHandle *handle);
OH_UI_ViewHandle *AdoptView(UIView *view);
ViewState *GetState(const OH_UI_ViewHandle *handle, StateSlot slot);
bool SetState(OH_UI_ViewHandle *handle, StateSlot slot, ViewState *state);

} // namespace UiCapi
} // namespace OHOS

#endif
