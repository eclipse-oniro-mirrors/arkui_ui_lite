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
 * @file oh_uitest.h
 * @brief Declares in-process UI test APIs for small-system XTS modules.
 *
 * Call these functions on the UI thread of the application after its root view
 * is ready. Find operations return borrowed handles. Removing a view or its
 * ancestor invalidates its handle. Obtain a new handle after reattaching a view.
 */

#ifndef OH_UITEST_H
#define OH_UITEST_H

#ifdef __cplusplus
#include <cstdint>
#else
#include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define OH_UITEST_ERR_OK 0
#define OH_UITEST_ERR_INVALID_HANDLE (-1)
#define OH_UITEST_ERR_NOT_FOUND (-2)
#define OH_UITEST_ERR_NOT_SUPPORTED (-3)
#define OH_UITEST_ERR_OUT_OF_MEMORY (-4)

/** @brief Identifies a view in the current application's UI tree. */
typedef struct UiTestView UiTestViewHandle;

/** @brief Specifies the view type to find. */
typedef enum {
    OH_UI_VIEW_LABEL = 0,
    OH_UI_VIEW_BUTTON = 1,
    OH_UI_VIEW_IMAGE = 2,
    OH_UI_VIEW_VIEW_GROUP = 3,
    OH_UI_VIEW_EDIT_TEXT = 4,
    OH_UI_VIEW_ROOT = 5,
} OH_UiTestViewType;

/**
 * @brief Finds the first view with the given ID.
 * @param viewId View ID as a nonempty null-terminated string.
 * @return A borrowed handle, or NULL if the view could not be found.
 */
UiTestViewHandle* OH_UiTest_FindById(const char* viewId);

/**
 * @brief Finds the first view whose displayed text contains the given text.
 * @param text Nonempty null-terminated text to match.
 * @return A borrowed handle, or NULL if the view could not be found.
 */
UiTestViewHandle* OH_UiTest_FindByText(const char* text);

/**
 * @brief Finds the first view of the given type.
 * @param type View type to match.
 * @return A borrowed handle, or NULL if the view could not be found.
 */
UiTestViewHandle* OH_UiTest_FindByType(OH_UiTestViewType type);

/**
 * @brief Dispatches a click to a view.
 * @param handle A handle returned by a find function.
 * @return OH_UITEST_ERR_OK on dispatch or OH_UITEST_ERR_INVALID_HANDLE for an invalid handle.
 */
int OH_UiTest_Click(UiTestViewHandle* handle);

/**
 * @brief Dispatches a long press to a view after the specified hold time.
 * @param handle A handle returned by a find function.
 * @param durationMs Hold time in milliseconds. Must be greater than zero.
 * @return OH_UITEST_ERR_OK on dispatch or a negative error code.
 */
int OH_UiTest_LongPress(UiTestViewHandle* handle, uint32_t durationMs);

/**
 * @brief Queues a swipe through the application's input dispatch.
 * @param startX Starting screen X coordinate.
 * @param startY Starting screen Y coordinate.
 * @param endX Ending screen X coordinate.
 * @param endY Ending screen Y coordinate.
 * @param durationMs Swipe duration in milliseconds. The event injector checks the duration and queue space.
 * @return OH_UITEST_ERR_OK if queued or OH_UITEST_ERR_NOT_SUPPORTED if the gesture cannot be queued.
 */
int OH_UiTest_Swipe(int32_t startX, int32_t startY, int32_t endX, int32_t endY, uint32_t durationMs);

/**
 * @brief Queues a drag from the center of a draggable view.
 * @param handle A handle returned by a find function.
 * @param dx Horizontal displacement in pixels.
 * @param dy Vertical displacement in pixels.
 * @param durationMs Drag duration in milliseconds. The event injector checks the duration and queue space.
 * @return OH_UITEST_ERR_OK if queued or a negative error code.
 */
int OH_UiTest_Drag(UiTestViewHandle* handle, int32_t dx, int32_t dy, uint32_t durationMs);

/**
 * @brief Sets the text of an editable view.
 * @param handle A handle returned by a find function.
 * @param text Null-terminated UTF-8 text to set.
 * @return OH_UITEST_ERR_OK on success or a negative error code.
 */
int OH_UiTest_InputText(UiTestViewHandle* handle, const char* text);

/**
 * @brief Reads a view property as a null-terminated string.
 * @param handle A handle returned by a find function.
 * @param key Property name. Supported keys are id, text, type, visible and bounds.
 * @param value Output buffer for the property value. Bounds use [left,top][right,bottom].
 * @param valueLen Size of value in bytes, including space for the null terminator.
 * @return OH_UITEST_ERR_OK on success, OH_UITEST_ERR_NOT_FOUND for an unavailable property,
 *         OH_UITEST_ERR_INVALID_HANDLE for an invalid handle, or OH_UITEST_ERR_NOT_SUPPORTED
 *         for an invalid or undersized output buffer.
 */
int OH_UiTest_GetProperty(UiTestViewHandle* handle, const char* key, char* value, uint32_t valueLen);

#ifdef __cplusplus
}
#endif

#endif // OH_UITEST_H
