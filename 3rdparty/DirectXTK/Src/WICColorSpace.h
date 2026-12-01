// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
#pragma once

#include <wincodec.h>
#include <wrl/client.h>
#include <cstring>

namespace DirectX::LoaderHelpers
{
    inline bool WICFrameIsSRGB(IWICBitmapFrameDecode* frame, bool defaultSRGB) noexcept
    {
        Microsoft::WRL::ComPtr<IWICMetadataQueryReader> metareader;
        GUID containerFormat;
        if (FAILED(frame->GetMetadataQueryReader(metareader.GetAddressOf()))
            || FAILED(metareader->GetContainerFormat(&containerFormat)))
            return false;

        bool sRGB = false;

        PROPVARIANT value;
        PropVariantInit(&value);

        // Check for colorspace chunks
        if (memcmp(&containerFormat, &GUID_ContainerFormatPng, sizeof(GUID)) == 0)
        {
            // Check for sRGB chunk
            if (SUCCEEDED(metareader->GetMetadataByName(L"/sRGB/RenderingIntent", &value)) && value.vt == VT_UI1)
            {
                sRGB = true;
            }
            else if (SUCCEEDED(metareader->GetMetadataByName(L"/gAMA/ImageGamma", &value)) && value.vt == VT_UI4)
            {
                sRGB = (value.uintVal == 45455);
            }
            else
            {
                sRGB = defaultSRGB;
            }
        }
#if defined(_XBOX_ONE) && defined(_TITLE)
        else if (memcmp(&containerFormat, &GUID_ContainerFormatJpeg, sizeof(GUID)) == 0)
        {
            if (SUCCEEDED(metareader->GetMetadataByName(L"/app1/ifd/exif/{ushort=40961}", &value)) && value.vt == VT_UI2)
            {
                sRGB = (value.uiVal == 1);
            }
            else
            {
                sRGB = defaultSRGB;
            }
        }
        else if (memcmp(&containerFormat, &GUID_ContainerFormatTiff, sizeof(GUID)) == 0)
        {
            if (SUCCEEDED(metareader->GetMetadataByName(L"/ifd/exif/{ushort=40961}", &value)) && value.vt == VT_UI2)
            {
                sRGB = (value.uiVal == 1);
            }
            else
            {
                sRGB = defaultSRGB;
            }
        }
#else
        else if (SUCCEEDED(metareader->GetMetadataByName(L"System.Image.ColorSpace", &value)) && value.vt == VT_UI2)
        {
            sRGB = (value.uiVal == 1);
        }
        else
        {
            sRGB = defaultSRGB;
        }
#endif

        PropVariantClear(&value);
        return sRGB;
    }
}
