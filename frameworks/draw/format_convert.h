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

#ifndef GRAPHIC_LITE_FORMAT_CONVERT_H
#define GRAPHIC_LITE_FORMAT_CONVERT_H

#include <cstdint>

namespace OHOS {
/**
 * @file format_convert.h
 * @brief Pixel format conversion helpers for low-memory image modes
 *        (RGB565 / ARGB4444), used when ENABLE_IMAGE_RGB565_MODE is enabled.
 */

/* Bytes per pixel in 16-bit formats (RGB565 / ARGB4444) */
constexpr uint8_t PIXEL_BYTES_16BIT = 2;
/* Bit shift to extract the high byte of a 16-bit pixel */
constexpr uint8_t HIGH_BYTE_SHIFT = 8;

/**
 * @brief Convert ARGB8888 pixels (stored as B, G, R, A bytes) to packed RGB565.
 */
static inline void ARGBConvertToRGB565(const uint8_t* src, uint8_t* dst, uint32_t pixelCount)
{
    for (uint32_t i = 0; i < pixelCount; i++) {
        uint16_t rgb565 = static_cast<uint16_t>(((src[i * 4 + 2] >> 3) << 11) | // 11: red offset in RGB565
                                                ((src[i * 4 + 1] >> 2) << 5) |  // 5: green offset in RGB565
                                                (src[i * 4 + 0] >> 3));
        dst[i * PIXEL_BYTES_16BIT + 0] = static_cast<uint8_t>(rgb565 & 0xFF);                      // 0: low byte
        dst[i * PIXEL_BYTES_16BIT + 1] = static_cast<uint8_t>((rgb565 >> HIGH_BYTE_SHIFT) & 0xFF); // 1: high byte
    }
}

/**
 * @brief Convert RGB888 pixels (stored as R, G, B bytes) to packed RGB565.
 */
static inline void RGBConvertToRGB565(const uint8_t* src, uint8_t* dst, uint32_t pixelCount)
{
    for (uint32_t i = 0; i < pixelCount; i++) {
        uint16_t rgb565 = static_cast<uint16_t>(((src[i * 3 + 0] >> 3) << 11) | // 11: red offset in RGB565
                                                ((src[i * 3 + 1] >> 2) << 5) |  // 5: green offset in RGB565
                                                (src[i * 3 + 2] >> 3));
        dst[i * PIXEL_BYTES_16BIT + 0] = static_cast<uint8_t>(rgb565 & 0xFF);                      // 0: low byte
        dst[i * PIXEL_BYTES_16BIT + 1] = static_cast<uint8_t>((rgb565 >> HIGH_BYTE_SHIFT) & 0xFF); // 1: high byte
    }
}

/**
 * @brief Convert RGBA pixels (stored as R, G, B, A bytes) to packed ARGB4444: A(4) R(4) G(4) B(4).
 */
static inline void RGBAConvertToARGB4444(const uint8_t* src, uint8_t* dst, uint32_t pixelCount)
{
    for (uint32_t i = 0; i < pixelCount; i++) {
        uint16_t argb4444 = static_cast<uint16_t>(((src[i * 4 + 3] >> 4) << 12) | // 12: alpha offset in ARGB4444
                                                  ((src[i * 4 + 0] >> 4) << 8) |  // 8: red offset in ARGB4444
                                                  ((src[i * 4 + 1] >> 4) << 4) |  // 4: green offset in ARGB4444
                                                  (src[i * 4 + 2] >> 4));
        dst[i * PIXEL_BYTES_16BIT + 0] = static_cast<uint8_t>(argb4444 & 0xFF);                      // 0: low byte
        dst[i * PIXEL_BYTES_16BIT + 1] = static_cast<uint8_t>((argb4444 >> HIGH_BYTE_SHIFT) & 0xFF); // 1: high byte
    }
}
} // namespace OHOS
#endif // GRAPHIC_LITE_FORMAT_CONVERT_H
