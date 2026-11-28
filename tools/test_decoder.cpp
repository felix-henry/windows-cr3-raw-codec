#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <wincodec.h>
#include <wincodecsdk.h>
#include <shlwapi.h>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>
#include "../src/Guid.h"

namespace
{
template <typename T>
class ComPtr
{
public:
    ComPtr() = default;
    ~ComPtr() { Reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    T** Put()
    {
        Reset();
        return &ptr_;
    }

    T* Get() const { return ptr_; }
    T* operator->() const { return ptr_; }
    explicit operator bool() const { return ptr_ != nullptr; }

    void Reset()
    {
        if (ptr_)
        {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

private:
    T* ptr_ = nullptr;
};

HRESULT SaveSourceAsImage(IWICImagingFactory* factory, IWICBitmapSource* source, const wchar_t* outPath)
{
    ComPtr<IWICStream> stream;
    HRESULT hr = factory->CreateStream(stream.Put());
    if (FAILED(hr))
        return hr;

    hr = stream->InitializeFromFilename(outPath, GENERIC_WRITE);
    if (FAILED(hr))
        return hr;

    const std::wstring ext = std::filesystem::path(outPath).extension().wstring();
    const bool isJpeg = (_wcsicmp(ext.c_str(), L".jpg") == 0 || _wcsicmp(ext.c_str(), L".jpeg") == 0);
    const GUID containerFmt = isJpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng;

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(containerFmt, nullptr, encoder.Put());
    if (FAILED(hr))
        return hr;

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr))
        return hr;

    ComPtr<IWICBitmapFrameEncode> frameEncode;
    ComPtr<IPropertyBag2> props;
    hr = encoder->CreateNewFrame(frameEncode.Put(), isJpeg ? props.Put() : nullptr);
    if (FAILED(hr))
        return hr;

    hr = frameEncode->Initialize(isJpeg ? props.Get() : nullptr);
    if (FAILED(hr))
        return hr;

    UINT width = 0, height = 0;
    hr = source->GetSize(&width, &height);
    if (FAILED(hr))
        return hr;

    hr = frameEncode->SetSize(width, height);
    if (FAILED(hr))
        return hr;

    WICPixelFormatGUID srcFmt{};
    source->GetPixelFormat(&srcFmt);
    WICPixelFormatGUID format = (!isJpeg && srcFmt == GUID_WICPixelFormat48bppBGR)
                                    ? GUID_WICPixelFormat48bppBGR
                                    : GUID_WICPixelFormat24bppBGR;
    hr = frameEncode->SetPixelFormat(&format);
    if (FAILED(hr))
        return hr;

    hr = frameEncode->WriteSource(source, nullptr);
    if (FAILED(hr))
        return hr;

    hr = frameEncode->Commit();
    if (FAILED(hr))
        return hr;

    return encoder->Commit();
}

void PrintMetadataSummary(IWICBitmapFrameDecode* frame)
{
    ComPtr<IWICMetadataBlockReader> blockReader;
    if (SUCCEEDED(frame->QueryInterface(IID_PPV_ARGS(blockReader.Put()))) && blockReader)
    {
        UINT blockCount = 0;
        blockReader->GetCount(&blockCount);
        std::wprintf(L"Metadata Blocks      : %u\n", blockCount);
    }

    ComPtr<IWICMetadataQueryReader> qr;
    HRESULT hr = frame->GetMetadataQueryReader(qr.Put());
    if (FAILED(hr) || !qr)
    {
        std::fwprintf(stderr, L"GetMetadataQueryReader failed: 0x%08X\n", hr);
        return;
    }

    auto readStr = [&](const wchar_t* query, const wchar_t* label) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(qr->GetMetadataByName(query, &pv)))
        {
            if (pv.vt == VT_LPSTR && pv.pszVal)
                std::printf("%-21ls: %s\n", label, pv.pszVal);
            else if (pv.vt == VT_LPWSTR && pv.pwszVal)
                std::wprintf(L"%-21ls: %s\n", label, pv.pwszVal);
        }
        PropVariantClear(&pv);
    };

    readStr(L"/ifd/{ushort=271}", L"Camera Make");
    readStr(L"/ifd/{ushort=272}", L"Camera Model");
    readStr(L"/ifd/exif/{ushort=42036}", L"Lens Model");
    readStr(L"/ifd/exif/{ushort=36867}", L"DateTimeOriginal");

    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(qr->GetMetadataByName(L"/ifd/exif/{ushort=34855}", &pv)) && pv.vt == VT_UI2)
        std::wprintf(L"%-21ls: %u\n", L"ISO", pv.uiVal);
    PropVariantClear(&pv);

    if (SUCCEEDED(qr->GetMetadataByName(L"/ifd/exif/{ushort=33437}", &pv)) && pv.vt == VT_UI8 && pv.uhVal.HighPart > 0)
        std::wprintf(L"%-21ls: f/%.1f\n", L"Aperture", static_cast<double>(pv.uhVal.LowPart) / pv.uhVal.HighPart);
    PropVariantClear(&pv);

    if (SUCCEEDED(qr->GetMetadataByName(L"/ifd/exif/{ushort=33434}", &pv)) && pv.vt == VT_UI8 && pv.uhVal.HighPart > 0)
    {
        const double sec = static_cast<double>(pv.uhVal.LowPart) / pv.uhVal.HighPart;
        if (sec > 0.0 && sec < 0.5)
            std::wprintf(L"%-21ls: 1/%.0f s\n", L"Shutter Speed", 1.0 / sec);
        else
            std::wprintf(L"%-21ls: %.2f s\n", L"Shutter Speed", sec);
    }
    PropVariantClear(&pv);

    if (SUCCEEDED(qr->GetMetadataByName(L"/ifd/exif/{ushort=37386}", &pv)) && pv.vt == VT_UI8 && pv.uhVal.HighPart > 0)
        std::wprintf(L"%-21ls: %.1f mm\n", L"Focal Length", static_cast<double>(pv.uhVal.LowPart) / pv.uhVal.HighPart);
    PropVariantClear(&pv);

    if (SUCCEEDED(qr->GetMetadataByName(L"/ifd/exif/{ushort=37380}", &pv)) && pv.vt == VT_I8 && pv.hVal.HighPart != 0)
    {
        const double ev = static_cast<double>(static_cast<int32_t>(pv.hVal.LowPart)) / pv.hVal.HighPart;
        std::wprintf(L"%-21ls: %+.2f EV\n", L"Exposure Bias", ev);
    }
    PropVariantClear(&pv);

    if (SUCCEEDED(qr->GetMetadataByName(L"/ifd/exif/{ushort=37385}", &pv)) && pv.vt == VT_UI2)
        std::wprintf(L"%-21ls: 0x%X\n", L"Flash", pv.uiVal);
    PropVariantClear(&pv);

    if (SUCCEEDED(qr->GetMetadataByName(L"/ifd/exif/{ushort=41987}", &pv)) && pv.vt == VT_UI2)
        std::wprintf(L"%-21ls: %s\n", L"White Balance", pv.uiVal == 0 ? L"Auto" : L"Manual");
    PropVariantClear(&pv);

    readStr(L"/ifd/exif/{ushort=37521}", L"SubSecTimeOriginal");
    readStr(L"/ifd/{ushort=33432}", L"Copyright");
    if (SUCCEEDED(qr->GetMetadataByName(L"/ifd/{ushort=18246}", &pv)) && pv.vt == VT_UI2)
        std::wprintf(L"%-21ls: %u/5\n", L"Rating", pv.uiVal);
    PropVariantClear(&pv);

    readStr(L"/ifd/gps/{ushort=1}", L"GPS Lat Ref");
    readStr(L"/ifd/gps/{ushort=3}", L"GPS Lon Ref");
}

void PrintColorStats(IWICBitmapSource* source)
{
    UINT width = 0, height = 0;
    if (FAILED(source->GetSize(&width, &height)) || width == 0 || height == 0)
        return;

    WICPixelFormatGUID fmt{};
    if (FAILED(source->GetPixelFormat(&fmt)) || fmt != GUID_WICPixelFormat24bppBGR)
        return;

    const UINT stride = width * 3u;
    std::vector<uint8_t> row(stride);

    uint64_t sumR = 0, sumG = 0, sumB = 0;
    uint64_t clippedR = 0, clippedG = 0, clippedB = 0;
    const uint64_t totalPixels = static_cast<uint64_t>(width) * height;

    WICRect rc{0, 0, static_cast<INT>(width), 1};
    for (UINT y = 0; y < height; ++y)
    {
        rc.Y = static_cast<INT>(y);
        if (FAILED(source->CopyPixels(&rc, stride, stride, row.data())))
            return;

        for (UINT x = 0; x < width; ++x)
        {
            const uint8_t b = row[x * 3 + 0];
            const uint8_t g = row[x * 3 + 1];
            const uint8_t r = row[x * 3 + 2];
            sumB += b;
            sumG += g;
            sumR += r;
            if (r == 255) ++clippedR;
            if (g == 255) ++clippedG;
            if (b == 255) ++clippedB;
        }
    }

    std::printf("Color Stats (mean R/G/B): %.1f / %.1f / %.1f\n",
        static_cast<double>(sumR) / totalPixels,
        static_cast<double>(sumG) / totalPixels,
        static_cast<double>(sumB) / totalPixels);
    std::printf("Clipped 255 pixels (R/G/B): %.3f%% / %.3f%% / %.3f%%\n",
        100.0 * clippedR / totalPixels,
        100.0 * clippedG / totalPixels,
        100.0 * clippedB / totalPixels);
}
struct DecoderRunOptions
{
    std::wstring inputPath;
    std::wstring outputPath;
    std::wstring directDllPath;
    bool testThumb = false;
    bool testMeta = false;
    bool testPreview = false;
    bool testTransform = false;
    bool verify16Bit = false;
};

int RunDecoderChecks(const DecoderRunOptions& opts)
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr))
    {
        std::fwprintf(stderr, L"CoInitializeEx failed: 0x%08X\n", hr);
        return 1;
    }

    int exitCode = 0;
    HMODULE loadedCodecDll = nullptr;
    {
        ComPtr<IWICImagingFactory> factory;
        hr = CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.Put()));
        if (FAILED(hr))
        {
            std::fwprintf(stderr, L"Failed to create IWICImagingFactory: 0x%08X\n", hr);
            exitCode = 1;
        }
        else
        {
            ComPtr<IWICBitmapDecoder> decoder;
            if (!opts.directDllPath.empty())
            {
                loadedCodecDll = LoadLibraryW(opts.directDllPath.c_str());
                if (!loadedCodecDll)
                {
                    std::fwprintf(stderr, L"LoadLibraryW failed for %s (err=%lu)\n", opts.directDllPath.c_str(), GetLastError());
                    exitCode = 1;
                }
                else
                {
                    using DllGetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
                    auto fn = reinterpret_cast<DllGetClassObjectFn>(GetProcAddress(loadedCodecDll, "DllGetClassObject"));
                    ComPtr<IClassFactory> cf;
                    ComPtr<IWICStream> inStream;
                    if (!fn || FAILED(hr = fn(CLSID_CR3WICDecoder, IID_PPV_ARGS(cf.Put()))) ||
                        FAILED(hr = cf->CreateInstance(nullptr, IID_PPV_ARGS(decoder.Put()))) ||
                        FAILED(hr = factory->CreateStream(inStream.Put())) ||
                        FAILED(hr = inStream->InitializeFromFilename(opts.inputPath.c_str(), GENERIC_READ)))
                    {
                        std::fwprintf(stderr, L"Direct DLL setup failed: 0x%08X\n", hr);
                        exitCode = 1;
                    }
                    else
                    {
                        DWORD caps = 0;
                        hr = decoder->QueryCapability(inStream.Get(), &caps);
                        std::wprintf(L"Direct DLL QueryCapability: hr=0x%08X caps=0x%X\n", hr, caps);
                        if (SUCCEEDED(hr))
                            hr = decoder->Initialize(inStream.Get(), WICDecodeMetadataCacheOnDemand);
                        if (FAILED(hr))
                        {
                            std::fwprintf(stderr, L"Direct DLL Initialize failed: 0x%08X\n", hr);
                            exitCode = 1;
                        }
                    }
                }
            }
            else
            {
                hr = factory->CreateDecoderFromFilename(
                    opts.inputPath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder.Put());
                if (FAILED(hr))
                {
                    std::fwprintf(stderr, L"CreateDecoderFromFilename failed: 0x%08X\n", hr);
                    std::fwprintf(stderr, L"Ensure CR3WICCodec.dll is registered via install.ps1 / regsvr32.\n");
                    exitCode = 1;
                }
            }

            if (exitCode == 0 && decoder)
            {
                ComPtr<IWICBitmapDecoderInfo> decoderInfo;
                if (opts.directDllPath.empty() && SUCCEEDED(decoder->GetDecoderInfo(decoderInfo.Put())))
                {
                    CLSID clsid{};
                    decoderInfo->GetCLSID(&clsid);
                    wchar_t clsidBuf[64]{};
                    StringFromGUID2(clsid, clsidBuf, _countof(clsidBuf));

                    UINT len = 0;
                    decoderInfo->GetFriendlyName(0, nullptr, &len);
                    std::wstring friendly(len, L'\0');
                    if (len > 0)
                        decoderInfo->GetFriendlyName(len, friendly.data(), &len);

                    std::wprintf(L"WIC Decoder selected : %s\n", friendly.c_str());
                    std::wprintf(L"WIC Decoder CLSID    : %s (%s)\n",
                        clsidBuf,
                        (clsid == CLSID_CR3WICDecoder) ? L"CR3WICCodec MATCH" : L"WARNING: different decoder!");
                }

                UINT frameCount = 0;
                if (FAILED(decoder->GetFrameCount(&frameCount)) || frameCount != 1)
                {
                    std::fwprintf(stderr, L"GetFrameCount unexpected result: %u\n", frameCount);
                    exitCode = 1;
                }

                UINT colorCtxCount = 0;
                if (FAILED(decoder->GetColorContexts(0, nullptr, &colorCtxCount)) || colorCtxCount != 1)
                {
                    std::fwprintf(stderr, L"Decoder GetColorContexts unexpected count: %u\n", colorCtxCount);
                    exitCode = 1;
                }

                ComPtr<IWICBitmapFrameDecode> frame;
                hr = decoder->GetFrame(0, frame.Put());
                if (FAILED(hr))
                {
                    std::fwprintf(stderr, L"GetFrame(0) failed: 0x%08X\n", hr);
                    exitCode = 1;
                }
                else
                {
                    UINT w = 0, h = 0;
                    frame->GetSize(&w, &h);
                    std::wprintf(L"Full RAW Dimensions  : %u x %u\n", w, h);

                    if (opts.verify16Bit)
                    {
                        WICPixelFormatGUID pf{};
                        if (FAILED(frame->GetPixelFormat(&pf)) || pf != GUID_WICPixelFormat48bppBGR)
                        {
                            std::fwprintf(stderr, L"Expected GUID_WICPixelFormat48bppBGR when --verify-16bit is set\n");
                            exitCode = 1;
                        }
                        else
                        {
                            std::wprintf(L"Pixel Format Check   : 48bppBGR (OK)\n");
                        }
                    }

                    if (opts.testMeta)
                    {
                        PrintMetadataSummary(frame.Get());
                        ComPtr<IWICMetadataBlockReader> blk;
                        UINT blkCount = 0;
                        if (FAILED(frame->QueryInterface(IID_PPV_ARGS(blk.Put()))) || FAILED(blk->GetCount(&blkCount)) || blkCount == 0)
                        {
                            std::fwprintf(stderr, L"IWICMetadataBlockReader check failed\n");
                            exitCode = 1;
                        }
                    }

                    if (opts.testPreview)
                    {
                        ComPtr<IWICBitmapSource> preview;
                        hr = decoder->GetPreview(preview.Put());
                        if (SUCCEEDED(hr) && preview)
                        {
                            UINT pw = 0, ph = 0;
                            preview->GetSize(&pw, &ph);
                            std::wprintf(L"Preview Dimensions   : %u x %u\n", pw, ph);
                        }
                        else
                        {
                            std::fwprintf(stderr, L"GetPreview failed: 0x%08X\n", hr);
                            exitCode = 1;
                        }
                    }

                    if (opts.testTransform)
                    {
                        ComPtr<IWICBitmapSourceTransform> transform;
                        hr = frame->QueryInterface(IID_PPV_ARGS(transform.Put()));
                        BOOL supported = FALSE;
                        UINT txW = 1200, txH = 801;
                        WICPixelFormatGUID txFmt = GUID_WICPixelFormat24bppBGR;
                        if (SUCCEEDED(hr) && transform &&
                            SUCCEEDED(transform->DoesSupportTransform(WICBitmapTransformRotate0, &supported)) && supported &&
                            SUCCEEDED(transform->GetClosestSize(&txW, &txH)) &&
                            SUCCEEDED(transform->GetClosestPixelFormat(&txFmt)))
                        {
                            const UINT reqW = 1200;
                            const UINT reqH = (w > 0) ? (1200u * h / w) : 801;
                            const UINT txStride = reqW * 3u;
                            std::vector<uint8_t> txBuf(static_cast<size_t>(txStride) * reqH);
                            hr = transform->CopyPixels(
                                nullptr, reqW, reqH, &txFmt, WICBitmapTransformRotate0,
                                txStride, static_cast<UINT>(txBuf.size()), txBuf.data());
                            if (SUCCEEDED(hr))
                                std::wprintf(L"Transform Scaled     : %u x %u (closest native %u x %u)\n", reqW, reqH, txW, txH);
                            else
                            {
                                std::fwprintf(stderr, L"Transform CopyPixels failed: 0x%08X\n", hr);
                                exitCode = 1;
                            }

                            BOOL supRot = FALSE;
                            const UINT rotStride = reqH * 3u;
                            std::vector<uint8_t> rotBuf(static_cast<size_t>(rotStride) * reqW);
                            if (SUCCEEDED(transform->DoesSupportTransform(WICBitmapTransformRotate90, &supRot)) && supRot &&
                                SUCCEEDED(transform->CopyPixels(
                                    nullptr, reqW, reqH, &txFmt, WICBitmapTransformRotate90,
                                    rotStride, static_cast<UINT>(rotBuf.size()), rotBuf.data())))
                            {
                                std::wprintf(L"Transform Rotate90   : %u x %u (OK)\n", reqH, reqW);
                            }
                            else
                            {
                                std::fwprintf(stderr, L"Transform Rotate90 failed\n");
                                exitCode = 1;
                            }
                        }
                        else
                        {
                            std::fwprintf(stderr, L"IWICBitmapSourceTransform check failed: 0x%08X\n", hr);
                            exitCode = 1;
                        }
                    }

                    if (opts.testThumb)
                    {
                        ComPtr<IWICBitmapSource> thumb;
                        hr = frame->GetThumbnail(thumb.Put());
                        if (SUCCEEDED(hr) && thumb)
                        {
                            UINT tw = 0, th = 0;
                            thumb->GetSize(&tw, &th);
                            std::wprintf(L"Half-Size RAW Thumb  : %u x %u\n", tw, th);

                            std::filesystem::path tp(opts.outputPath);
                            std::wstring thumbOut = (tp.parent_path() / (tp.stem().wstring() + L"_thumb.png")).wstring();
                            hr = SaveSourceAsImage(factory.Get(), thumb.Get(), thumbOut.c_str());
                            if (SUCCEEDED(hr))
                                std::wprintf(L"Saved thumbnail PNG  : %s\n", thumbOut.c_str());
                            else
                                std::fwprintf(stderr, L"Failed saving thumbnail PNG: 0x%08X\n", hr);
                        }
                        else
                        {
                            std::fwprintf(stderr, L"GetThumbnail failed: 0x%08X\n", hr);
                        }
                    }

                    const ULONGLONG t0 = GetTickCount64();
                    hr = SaveSourceAsImage(factory.Get(), frame.Get(), opts.outputPath.c_str());
                    const ULONGLONG elapsedMs = GetTickCount64() - t0;
                    if (FAILED(hr))
                    {
                        std::fwprintf(stderr, L"SaveSourceAsImage failed: 0x%08X\n", hr);
                        exitCode = 1;
                    }
                    else
                    {
                        std::wprintf(L"Decoded & saved image: %s (%llu ms)\n", opts.outputPath.c_str(), elapsedMs);
                        PrintColorStats(frame.Get());
                    }
                }
            }
        }
    }

    if (loadedCodecDll)
        FreeLibrary(loadedCodecDll);

    CoUninitialize();
    return exitCode;
}

DWORD WINAPI LowStackThreadProc(LPVOID param)
{
    return static_cast<DWORD>(RunDecoderChecks(*static_cast<const DecoderRunOptions*>(param)));
}

int RunContractAndCorruptStreamChecks(const DecoderRunOptions& opts)
{
    if (opts.directDllPath.empty())
        return 0;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr))
        return 1;

    int exitCode = 0;
    HMODULE dll = LoadLibraryW(opts.directDllPath.c_str());
    if (!dll)
    {
        CoUninitialize();
        return 1;
    }

    {
        using DllGetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
        auto fn = reinterpret_cast<DllGetClassObjectFn>(GetProcAddress(dll, "DllGetClassObject"));
        ComPtr<IClassFactory> cf;
        ComPtr<IWICBitmapDecoder> decoder;
        if (!fn || FAILED(fn(CLSID_CR3WICDecoder, IID_PPV_ARGS(cf.Put()))) ||
            FAILED(cf->CreateInstance(nullptr, IID_PPV_ARGS(decoder.Put()))))
        {
            exitCode = 1;
        }
        else
        {
            // 1. Uninitialized decoder must return WINCODEC_ERR_NOTINITIALIZED across methods
            UINT cnt = 99;
            UINT ctx = 99;
            ComPtr<IWICBitmapFrameDecode> frame;
            ComPtr<IWICBitmapSource> preview;
            ComPtr<IWICMetadataQueryReader> qr;
            if (decoder->GetFrameCount(&cnt) != WINCODEC_ERR_NOTINITIALIZED ||
                decoder->GetColorContexts(0, nullptr, &ctx) != WINCODEC_ERR_NOTINITIALIZED ||
                decoder->GetFrame(0, frame.Put()) != WINCODEC_ERR_NOTINITIALIZED ||
                decoder->GetPreview(preview.Put()) != WINCODEC_ERR_NOTINITIALIZED ||
                decoder->GetMetadataQueryReader(qr.Put()) != WINCODEC_ERR_NOTINITIALIZED)
            {
                std::fwprintf(stderr, L"Contract check failed: uninitialized state did not return WINCODEC_ERR_NOTINITIALIZED\n");
                exitCode = 1;
            }

            // 2. Non-CR3 and truncated CR3 streams must fail cleanly without crashing
            ComPtr<IWICImagingFactory> factory;
            ComPtr<IWICStream> badStream;
            BYTE junk[32] = {0x00, 0x00, 0x00, 0x18, 'f', 't', 'y', 'p', 'm', 'p', '4', '2'};
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.Put()))) &&
                SUCCEEDED(factory->CreateStream(badStream.Put())) &&
                SUCCEEDED(badStream->InitializeFromMemory(junk, sizeof(junk))))
            {
                DWORD caps = 0;
                if (SUCCEEDED(decoder->QueryCapability(badStream.Get(), &caps)) ||
                    SUCCEEDED(decoder->Initialize(badStream.Get(), WICDecodeMetadataCacheOnDemand)))
                {
                    std::fwprintf(stderr, L"Contract check failed: invalid stream unexpectedly succeeded\n");
                    exitCode = 1;
                }
            }

            // Truncated real CR3 prefix (first 1024 bytes only)
            FILE* fp = nullptr;
            if (factory && _wfopen_s(&fp, opts.inputPath.c_str(), L"rb") == 0 && fp)
            {
                std::vector<BYTE> head(1024);
                const size_t nRead = std::fread(head.data(), 1, head.size(), fp);
                std::fclose(fp);
                ComPtr<IWICStream> truncStream;
                if (nRead > 0 &&
                    SUCCEEDED(factory->CreateStream(truncStream.Put())) &&
                    SUCCEEDED(truncStream->InitializeFromMemory(head.data(), static_cast<DWORD>(nRead))))
                {
                    if (SUCCEEDED(decoder->Initialize(truncStream.Get(), WICDecodeMetadataCacheOnDemand)))
                    {
                        std::fwprintf(stderr, L"Contract check failed: truncated stream unexpectedly succeeded\n");
                        exitCode = 1;
                    }
                }
            }

            // 3. Re-initializing + CopyPixels/Transform boundary checks + GetColorContexts on frame
            ComPtr<IWICStream> goodStream;
            if (factory && SUCCEEDED(factory->CreateStream(goodStream.Put())) &&
                SUCCEEDED(goodStream->InitializeFromFilename(opts.inputPath.c_str(), GENERIC_READ)))
            {
                ComPtr<IWICBitmapFrameDecode> goodFrame;
                ComPtr<IWICBitmapSourceTransform> tx;
                if (FAILED(decoder->Initialize(goodStream.Get(), WICDecodeMetadataCacheOnDemand)) ||
                    FAILED(decoder->Initialize(goodStream.Get(), WICDecodeMetadataCacheOnDemand)) ||
                    FAILED(decoder->GetFrameCount(&cnt)) || cnt != 1 ||
                    FAILED(decoder->GetFrame(0, goodFrame.Put())) ||
                    FAILED(goodFrame->GetColorContexts(0, nullptr, &ctx)) || ctx != 1 ||
                    FAILED(goodFrame->QueryInterface(IID_PPV_ARGS(tx.Put()))))
                {
                    std::fwprintf(stderr, L"Contract check failed: re-initialize or frame contracts failed\n");
                    exitCode = 1;
                }
                else
                {
                    BYTE tiny[4]{};
                    WICRect badRect{-1, 0, 10, 10};
                    WICPixelFormatGUID bgrFmt = GUID_WICPixelFormat24bppBGR;
                    const HRESULT invTransformHr = tx->CopyPixels(
                        nullptr, 100, 100, &bgrFmt, static_cast<WICBitmapTransformOptions>(0x100), 300, sizeof(tiny), tiny);
                    const HRESULT badRectHr = goodFrame->CopyPixels(&badRect, 30, sizeof(tiny), tiny);
                    if (invTransformHr != WINCODEC_ERR_UNSUPPORTEDOPERATION || SUCCEEDED(badRectHr))
                    {
                        std::fwprintf(stderr, L"Contract check failed: boundary checks returned 0x%08X / 0x%08X\n", invTransformHr, badRectHr);
                        exitCode = 1;
                    }
                }
            }
        }
    }

    // 4. Parallel low-stack Explorer/RTWorkQ stress test (4 concurrent 256 KB stack threads)
    if (exitCode == 0)
    {
        using DllGetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
        auto getClassObj = reinterpret_cast<DllGetClassObjectFn>(GetProcAddress(dll, "DllGetClassObject"));
        struct StressWorkerCtx
        {
            const wchar_t* inputPath;
            DllGetClassObjectFn getClassObj;
            int status;
        };
        auto workerProc = [](LPVOID raw) -> DWORD {
            auto* c = static_cast<StressWorkerCtx*>(raw);
            c->status = 1;
            if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
                return 1;
            {
                ComPtr<IWICImagingFactory> factory;
                ComPtr<IWICStream> stream;
                ComPtr<IClassFactory> cf;
                ComPtr<IWICBitmapDecoder> dec;
                ComPtr<IWICBitmapFrameDecode> frm;
                ComPtr<IWICMetadataQueryReader> qr;
                ComPtr<IWICBitmapSource> thumb;
                UINT pw = 0, ph = 0;
                if (c->getClassObj &&
                    SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.Put()))) &&
                    SUCCEEDED(factory->CreateStream(stream.Put())) &&
                    SUCCEEDED(stream->InitializeFromFilename(c->inputPath, GENERIC_READ)) &&
                    SUCCEEDED(c->getClassObj(CLSID_CR3WICDecoder, IID_PPV_ARGS(cf.Put()))) &&
                    SUCCEEDED(cf->CreateInstance(nullptr, IID_PPV_ARGS(dec.Put()))) &&
                    SUCCEEDED(dec->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand)) &&
                    SUCCEEDED(dec->GetFrame(0, frm.Put())) &&
                    SUCCEEDED(frm->GetMetadataQueryReader(qr.Put())) &&
                    SUCCEEDED(frm->GetThumbnail(thumb.Put())) &&
                    SUCCEEDED(thumb->GetSize(&pw, &ph)) && pw > 0 && ph > 0)
                {
                    c->status = 0;
                }
            }
            CoUninitialize();
            return static_cast<DWORD>(c->status);
        };

        StressWorkerCtx ctxs[4]{
            {opts.inputPath.c_str(), getClassObj, 1},
            {opts.inputPath.c_str(), getClassObj, 1},
            {opts.inputPath.c_str(), getClassObj, 1},
            {opts.inputPath.c_str(), getClassObj, 1},
        };
        HANDLE threads[4]{};
        for (int i = 0; i < 4; ++i)
        {
            threads[i] = CreateThread(nullptr, 256u * 1024u, workerProc, &ctxs[i], STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        }
        WaitForMultipleObjects(4, threads, TRUE, INFINITE);
        for (int i = 0; i < 4; ++i)
        {
            DWORD ec = 1;
            if (threads[i])
            {
                GetExitCodeThread(threads[i], &ec);
                CloseHandle(threads[i]);
            }
            if (ec != 0 || ctxs[i].status != 0)
                exitCode = 1;
        }
        if (exitCode == 0)
            std::wprintf(L"Concurrent 4x256KB low-stack worker stress check: OK\n");
    }

    FreeLibrary(dll);
    CoUninitialize();
    if (exitCode == 0)
        std::wprintf(L"Contract & corrupt-stream checks: OK\n");
    return exitCode;
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2)
    {
        std::fwprintf(stderr, L"Usage: test_decoder.exe <input.cr3> [output.png|.jpg] [--thumb] [--meta] [--preview] [--transform] [--low-stack] [--verify-16bit] [--dll <CR3WICCodec.dll>]\n");
        return 1;
    }

    DecoderRunOptions opts;
    opts.inputPath = argv[1];
    bool lowStackTest = false;

    for (int i = 2; i < argc; ++i)
    {
        if (std::wcscmp(argv[i], L"--thumb") == 0)
            opts.testThumb = true;
        else if (std::wcscmp(argv[i], L"--meta") == 0)
            opts.testMeta = true;
        else if (std::wcscmp(argv[i], L"--preview") == 0)
            opts.testPreview = true;
        else if (std::wcscmp(argv[i], L"--transform") == 0)
            opts.testTransform = true;
        else if (std::wcscmp(argv[i], L"--low-stack") == 0)
            lowStackTest = true;
        else if (std::wcscmp(argv[i], L"--verify-16bit") == 0)
            opts.verify16Bit = true;
        else if (std::wcscmp(argv[i], L"--dll") == 0 && i + 1 < argc)
            opts.directDllPath = argv[++i];
        else if (opts.outputPath.empty())
            opts.outputPath = argv[i];
    }

    if (opts.outputPath.empty())
    {
        std::filesystem::path p(opts.inputPath);
        p.replace_extension(L".png");
        opts.outputPath = p.wstring();
    }

    if (!lowStackTest)
        return RunDecoderChecks(opts);

    if (RunContractAndCorruptStreamChecks(opts) != 0)
        return 1;

    // Windows threadpool / RTWorkQ threads run with tight stack reservations (~256 KB).
    constexpr SIZE_T kLowStackBytes = 256u * 1024u;
    std::wprintf(L"Running decoder checks on a 256 KB stack worker thread...\n");
    HANDLE thread = CreateThread(nullptr, kLowStackBytes, LowStackThreadProc, &opts, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread)
    {
        std::fwprintf(stderr, L"CreateThread failed: err=%lu\n", GetLastError());
        return 1;
    }

    WaitForSingleObject(thread, INFINITE);
    DWORD threadExit = 1;
    GetExitCodeThread(thread, &threadExit);
    CloseHandle(thread);
    if (threadExit != 0)
    {
        std::fwprintf(stderr, L"Low-stack worker thread failed with exit code: 0x%08lX\n", threadExit);
        return 1;
    }
    return 0;
}
