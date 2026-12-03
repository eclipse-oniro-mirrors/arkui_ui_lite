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

#include "components/ui_qrcode.h"
#include "gfx_utils/graphic_log.h"
#include "securec.h"
#include "draw/format_convert.h"
#include "engines/gfx/gfx_engine_manager.h"
#include "graphic_config.h"
#include "qrcode_generator.h"

namespace OHOS {
constexpr uint32_t BARCODE_VAL_MAX = BARCODE_MAX_PAYLOAD_LEN;
UIQrcode::UIQrcode()
    : width_(0), needDraw_(false), backgroundColor_(Color::White()), qrColor_(Color::Black()), qrcodeVal_(nullptr)
{
    style_ = &(StyleDefault::GetBackgroundTransparentStyle());
    imageInfo_ = {};
}

UIQrcode::~UIQrcode()
{
    if (qrcodeVal_ != nullptr) {
        UIFree(qrcodeVal_);
        qrcodeVal_ = nullptr;
    }

    if (imageInfo_.data != nullptr) {
        ImageCacheFree(imageInfo_);
        imageInfo_.data = nullptr;
    }

    ReleaseEncodedImage();
}

void UIQrcode::SetQrcodeType(QrcodeType type)
{
    if (qrcodeType_ == type) {
        return;
    }
    qrcodeType_ = type;
    RefreshQrcode();
}

void UIQrcode::ReleaseEncodedImage()
{
    if (qrImage_ != nullptr) {
        QrcodeImageFree(qrImage_);
        qrImage_ = nullptr;
    }
    if (barImage_ != nullptr) {
        BarcodeImageFree(barImage_);
        barImage_ = nullptr;
    }
}

void UIQrcode::SetQrcodeInfo(const char* val, ColorType backgroundColor, ColorType qrColor)
{
    if (val == nullptr) {
        GRAPHIC_LOGE("UIQrcode::SetQrcodeInfo val is null!\n");
        return;
    }
    uint32_t length = static_cast<uint32_t>(strlen(val));
    uint32_t maxLength = (qrcodeType_ == QRCODE_TYPE_BARCODE) ? BARCODE_VAL_MAX : QRCODE_VAL_MAX;

    if ((length > maxLength) || (length == 0)) {
        GRAPHIC_LOGE("UIQrcode::SetQrcodeInfo val length is equal 0 or greater than the limit!\n");
        return;
    }
    backgroundColor_ = backgroundColor;
    qrColor_ = qrColor;
    SetQrcodeVal(val, length);
    RefreshQrcode();
}

void UIQrcode::RefreshQrcode()
{
    Invalidate();
    if (!needDraw_) {
        needDraw_ = true;
    }
}

void UIQrcode::SetWidth(int16_t width)
{
    if (GetWidth() != width) {
        UIView::SetWidth(width);
        RefreshQrcode();
    }
}

void UIQrcode::SetHeight(int16_t height)
{
    if (GetHeight() != height) {
        UIView::SetHeight(height);
        RefreshQrcode();
    }
}

void UIQrcode::ReMeasure()
{
    if (!needDraw_) {
        return;
    }
    needDraw_ = false;
    if (qrcodeVal_ == nullptr) {
        GRAPHIC_LOGE("UIQrcode::ReMeasure qrcodeVal_ is null!\n");
        return;
    }
    ReleaseEncodedImage();
    if (!EncodeImage()) {
        return;
    }
    SetImageInfo();
    SetSrc(&imageInfo_);
}

bool UIQrcode::EncodeImage()
{
    if (qrcodeType_ == QRCODE_TYPE_BARCODE) {
        barImage_ = BarcodeImageEncodeString(qrcodeVal_);
        if (barImage_ == nullptr) {
            GRAPHIC_LOGE("UIQrcode::EncodeImage barImage_ is null!\n");
            return false;
        }
        return true;
    }
    qrImage_ = QrcodeImageEncodeString(qrcodeVal_, QRCODE_ECC_MEDIUM);
    if (qrImage_ == nullptr) {
        GRAPHIC_LOGE("UIQrcode::EncodeImage qrImage_ is null!\n");
        return false;
    }
    return true;
}

void UIQrcode::SetQrcodeVal(const char* qrcodeVal, uint32_t length)
{
    if (qrcodeVal_ != nullptr) {
        UIFree(qrcodeVal_);
        qrcodeVal_ = nullptr;
    }

    uint32_t len = static_cast<uint32_t>(length + 1);
    qrcodeVal_ = static_cast<char*>(UIMalloc(len));
    if (qrcodeVal_ != nullptr) {
        if (memcpy_s(qrcodeVal_, len, qrcodeVal, len) != EOK) {
            UIFree(reinterpret_cast<void*>(qrcodeVal_));
            qrcodeVal_ = nullptr;
        }
    }
}

void UIQrcode::SetImageInfo()
{
    if (qrcodeType_ == QRCODE_TYPE_BARCODE) {
        SetBarcodeImageInfo();
    } else {
        SetQrcodeImageInfo();
    }
}
void UIQrcode::SetQrcodeImageInfo()
{
    int16_t width = GetWidth();
    int16_t height = GetHeight();
    width_ = (width >= height) ? height : width;
    if ((width_ >= 0) && (static_cast<uint32_t>(width_) < qrImage_->width)) {
        GRAPHIC_LOGE("UIQrcode::SetQrcodeImageInfo width is less than the minimum qrImage_ width!\n");
        return;
    }
    imageInfo_.header.width = width;
    imageInfo_.header.height = height;
#if ENABLE_IMAGE_RGB565_MODE
    imageInfo_.header.colorMode = RGB565;
#else
    imageInfo_.header.colorMode = ARGB8888;
#endif
    width = BaseGfxEngine::GetInstance()->AlignImageWidth(width);
    imageInfo_.dataSize = width * imageInfo_.header.height * QRCODE_FACTOR_NUM;
    if (imageInfo_.data != nullptr) {
        ImageCacheFree(imageInfo_);
        imageInfo_.data = nullptr;
    }
    imageInfo_.data = reinterpret_cast<uint8_t*>(ImageCacheMalloc(imageInfo_));
    if (imageInfo_.data == nullptr) {
        GRAPHIC_LOGE("UIQrcode::SetQrcodeImageInfo imageInfo_.data is null!\n");
        return;
    }
    GenerateQrCode();
}
void UIQrcode::SetBarcodeImageInfo()
{
    int16_t width = GetWidth();
    int16_t height = GetHeight();
    width_ = width;
    if ((width_ >= 0) && (static_cast<uint32_t>(width_) < barImage_->width)) {
        GRAPHIC_LOGE("UIQrcode::SetBarcodeImageInfo width is less than the minimum barImage_ width!\n");
        return;
    }
    imageInfo_.header.width = width;
    imageInfo_.header.height = height;
#if ENABLE_IMAGE_RGB565_MODE
    imageInfo_.header.colorMode = RGB565;
#else
    imageInfo_.header.colorMode = ARGB8888;
#endif
    width = BaseGfxEngine::GetInstance()->AlignImageWidth(width);
    imageInfo_.dataSize = width * imageInfo_.header.height * QRCODE_FACTOR_NUM;
    if (imageInfo_.data != nullptr) {
        ImageCacheFree(imageInfo_);
        imageInfo_.data = nullptr;
    }
    imageInfo_.data = reinterpret_cast<uint8_t*>(ImageCacheMalloc(imageInfo_));
    if (imageInfo_.data == nullptr) {
        GRAPHIC_LOGE("UIQrcode::SetBarcodeImageInfo imageInfo_.data is null!\n");
        return;
    }
    GenerateBarcode();
}
void UIQrcode::GenerateQrCode()
{
    FillQrCodeBackgroundColor();

    FillQrCodeColor();
}
void UIQrcode::GenerateBarcode()
{
    FillQrCodeBackgroundColor();

    FillBarcodeColor();
}
void UIQrcode::FillQrCodeColor()
{
    int32_t qrWidth = qrImage_->width;
    if (qrWidth <= 0) {
        GRAPHIC_LOGE("UIQrcode::FillQrCodeColor generated qrImage_ size is less or equal 0!\n");
        return;
    }
    int16_t width = imageInfo_.header.width;
    int16_t height = imageInfo_.header.height;
    uint16_t outFilePixelPrescaler = width_ / qrWidth;
    int32_t offsetX = (width - outFilePixelPrescaler * qrWidth) / 2;    // 2: half
    int32_t offsetY = (height - outFilePixelPrescaler * qrWidth) / 2;   // 2: half

    width = BaseGfxEngine::GetInstance()->AlignImageWidth(width);
    uint8_t* destData = nullptr;
    int64_t oneLinePixel = width * QRCODE_FACTOR_NUM * outFilePixelPrescaler;
    int64_t oneLineOffsetPixel = (offsetY * width * QRCODE_FACTOR_NUM) + (offsetX * QRCODE_FACTOR_NUM);
    uint8_t *sourceData = qrImage_->data;
    for (int32_t y = 0; y < qrWidth; ++y) {
        destData = const_cast<uint8_t*>(imageInfo_.data) + (oneLinePixel * y) + oneLineOffsetPixel;
        for (int32_t x = 0; x < qrWidth; ++x) {
            if ((*sourceData & 1) != 0) {
                GetDestData(destData, outFilePixelPrescaler);
            }
            destData += QRCODE_FACTOR_NUM * outFilePixelPrescaler;
            sourceData++;
        }
    }
}

void UIQrcode::FillQrCodeBackgroundColor()
{
    uint8_t* initColorData = const_cast<uint8_t*>(imageInfo_.data);
#if ENABLE_IMAGE_RGB565_MODE
    uint16_t bgColor = static_cast<uint16_t>(((backgroundColor_.red >> 3) << 11) |   // 11: red offset in RGB565
                                             ((backgroundColor_.green >> 2) << 5) |  // 5: green offset in RGB565
                                             (backgroundColor_.blue >> 3));
    *(initColorData + 0) = static_cast<uint8_t>(bgColor & 0xFF); // 0: low byte
    *(initColorData + 1) = static_cast<uint8_t>((bgColor >> HIGH_BYTE_SHIFT) & 0xFF); // 1: high byte
#else
    *(initColorData + 0) = backgroundColor_.blue;  // 0: B channel
    *(initColorData + 1) = backgroundColor_.green; // 1: G channel
    *(initColorData + 2) = backgroundColor_.red;   // 2: R channel
    *(initColorData + 3) = OPA_OPAQUE;             // 3: Alpha channel
#endif

    uint32_t width = imageInfo_.header.width;
    width = BaseGfxEngine::GetInstance()->AlignImageWidth(width);

    uint8_t* tempColorData = initColorData;
    for (uint32_t col = 1; col < width; ++col) {
        initColorData += QRCODE_FACTOR_NUM;
        if (memcpy_s(initColorData, QRCODE_FACTOR_NUM, tempColorData, QRCODE_FACTOR_NUM) != EOK) {
            GRAPHIC_LOGE("UIQrcode::FillQrCodeBackgroundColor memcpy_s failed!\n");
            return;
        }
    }
    initColorData = tempColorData;
    int32_t deltaWidth = QRCODE_FACTOR_NUM * width;
    for (int16_t row = 1; row < imageInfo_.header.height; ++row) {
        initColorData += deltaWidth;
        if (memcpy_s(initColorData, deltaWidth, tempColorData, deltaWidth) != EOK) {
            GRAPHIC_LOGE("UIQrcode::FillQrCodeBackgroundColor memcpy_s failed!\n");
            return;
        }
    }
}

void UIQrcode::GetDestData(uint8_t* destData, int32_t outFilePixelPrescaler)
{
    uint32_t width = imageInfo_.header.width;
    width = BaseGfxEngine::GetInstance()->AlignImageWidth(width);

    for (int32_t x = 0; x < outFilePixelPrescaler; ++x) {
        uint8_t* tempData = destData + width * QRCODE_FACTOR_NUM * x;
        for (int32_t y = 0; y < outFilePixelPrescaler; ++y) {
#if ENABLE_IMAGE_RGB565_MODE
            uint16_t qrColor565 = static_cast<uint16_t>(((qrColor_.red >> 3) << 11) |   // 11: red offset in RGB565
                                                        ((qrColor_.green >> 2) << 5) |  // 5: green offset in RGB565
                                                        (qrColor_.blue >> 3));
            *(tempData + 0) = static_cast<uint8_t>(qrColor565 & 0xFF); // 0: low byte
            *(tempData + 1) = static_cast<uint8_t>((qrColor565 >> HIGH_BYTE_SHIFT) & 0xFF); // 1: high byte
#else
            *(tempData + 0) = qrColor_.blue;  // 0: B channel
            *(tempData + 1) = qrColor_.green; // 1: G channel
            *(tempData + 2) = qrColor_.red;   // 2: R channel
            *(tempData + 3) = OPA_OPAQUE;     // 3: Alpha channel
#endif
            tempData += QRCODE_FACTOR_NUM;
        }
    }
}

void UIQrcode::FillBarcodeColor()
{
    int32_t barWidth = static_cast<int32_t>(barImage_->width);
    if (barWidth <= 0) {
        GRAPHIC_LOGE("UIQrcode::FillBarcodeColor generated barImage_ size is less or equal 0!\n");
        return;
    }
    int16_t width = imageInfo_.header.width;
    int16_t height = imageInfo_.header.height;
    uint16_t outFilePixelPrescaler = static_cast<uint16_t>(width_ / barWidth);
    if (outFilePixelPrescaler == 0) {
        GRAPHIC_LOGE("UIQrcode::FillBarcodeColor  width is less than the minimum barImage_ width!\n");
        return;
    }
    int32_t offsetX = (width - outFilePixelPrescaler * barWidth) / 2;

    int64_t oneLineOffsetPixel = static_cast<int64_t>(offsetX) * QRCODE_FACTOR_NUM;
    uint8_t* destData = nullptr;
    for (int32_t x = 0; x < barWidth; ++x) {
        if (!BarcodeGetModule(barImage_, static_cast<uint32_t>(x))) {
            continue;
        }
        destData = const_cast<uint8_t*>(imageInfo_.data) + oneLineOffsetPixel +
            static_cast<int64_t>(x) * outFilePixelPrescaler * QRCODE_FACTOR_NUM;
        GetBarcodeDestData(destData, outFilePixelPrescaler, height);
    }
}

void UIQrcode::GetBarcodeDestData(uint8_t* destData, int32_t outFilePixelPrescaler, int32_t height)
{
    uint32_t width = imageInfo_.header.width;
    width = BaseGfxEngine::GetInstance()->AlignImageWidth(width);

    for (int32_t y = 0; y < height; ++y) {
        uint8_t* tempData = destData + static_cast<int64_t>(y) * width * QRCODE_FACTOR_NUM;
        for (int32_t x = 0; x < outFilePixelPrescaler; ++x) {
#if ENABLE_IMAGE_RGB565_MODE
            uint16_t qrColor565 = static_cast<uint16_t>(((qrColor_.red >> 3) << 11) |   // 11: red offset in RGB565
                                                        ((qrColor_.green >> 2) << 5) |  // 5: green offset in RGB565
                                                        (qrColor_.blue >> 3));
            *(tempData + 0) = static_cast<uint8_t>(qrColor565 & 0xFF); // 0: low byte
            *(tempData + 1) = static_cast<uint8_t>((qrColor565 >> HIGH_BYTE_SHIFT) & 0xFF); // 1: high byte
#else
            *(tempData + 0) = qrColor_.blue;  // 0: B channel
            *(tempData + 1) = qrColor_.green; // 1: G channel
            *(tempData + 2) = qrColor_.red;   // 2: R channel
            *(tempData + 3) = OPA_OPAQUE;     // 3: Alpha channel
#endif
            tempData += QRCODE_FACTOR_NUM;
        }
    }
}
} // namespace OHOS
