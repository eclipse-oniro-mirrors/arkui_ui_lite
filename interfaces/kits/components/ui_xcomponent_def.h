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

#ifndef GRAPHIC_LITE_UI_XCOMPONENT_DEF_H
#define GRAPHIC_LITE_UI_XCOMPONENT_DEF_H

#include <cstdint>

namespace OHOS {

constexpr uint8_t XCOMPONENT_DEFAULT_QUEUE_SIZE = 2;

inline bool IsValidXComponentSize(int32_t width, int32_t height)
{
    return width > 0 && height > 0;
}

} // namespace OHOS

#endif // GRAPHIC_LITE_UI_XCOMPONENT_DEF_H
