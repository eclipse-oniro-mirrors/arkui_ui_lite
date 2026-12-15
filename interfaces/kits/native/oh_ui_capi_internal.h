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

#include <cstdint>

/* The in-tree headers and the SDK C API headers both declare the legacy
 * aliases below. Their underlying types differ on LP64 targets (int64_t is
 * long, while ohos_types.h uses long long), so rename them while the in-tree
 * headers are parsed and then declare the SDK-compatible variants before the
 * SDK headers. The SDK header may redeclare int64/uint64 identically, which
 * is allowed in C++. */
#define boolean OH_UI_LegacyBoolean
#define int64 OH_UI_LegacyInt64
#define uint64 OH_UI_LegacyUint64
#include "ohos_types.h"
#include "hiview_log.h"
#undef boolean
#undef int64
#undef uint64
/* The product disables the SDK's legacy typedef, but the ArkUI Lite header
 * still declares boolean parameters. Keep their C ABI width as bool. */
#if defined(OH_SDK_NO_LEGACY_BOOLEAN)
typedef bool boolean;
#endif
typedef int64_t int64;
typedef uint64_t uint64;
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

}
}

#endif
