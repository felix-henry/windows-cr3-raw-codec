#include "LibRawProcessor.h"
#include "ComUtil.h"
#include "WicIStreamDatastream.h"
#include <libraw/libraw.h>
#include <wincodec.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string_view>

bool EnsureLibRawLoaded();

namespace
{
struct CodecTuning
{
    int demosaicQuality = 3;      // 3 = AHD (0=linear, 2=PPG, 3=AHD, 4=DCB, 11=DHT)
    int highlightMode = 2;        // 0=clip, 2=blend, 5=rebuild
    int noAutoBright = 0;         // 0=auto-bright with conservative thr, 1=fixed scale
    int chromaNoiseReduction = 0; // 0=off, 1=FBDD light, 2=FBDD full
    bool fastEmbeddedThumb = false;
    uint32_t outputBps = 8;       // 8 = 24bppBGR, 16 = 48bppBGR
    int outputColorSpace = 1;     // 1 = sRGB, 2 = Adobe RGB, 3 = Wide Gamut, 4 = ProPhoto, 5 = XYZ, 6 = ACES
};

uint32_t ReadBE32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t ReadBE64(const uint8_t* p)
{
    return (static_cast<uint64_t>(ReadBE32(p)) << 32) | ReadBE32(p + 4);
}

uint16_t ReadOrderedU16(const uint8_t* p, unsigned int ord)
{
    if (ord == 0x4d4d) // 'MM' big-endian
        return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

int32_t ReadOrderedI32(const uint8_t* p, unsigned int ord)
{
    uint32_t u = 0;
    if (ord == 0x4d4d)
    {
        u = (static_cast<uint32_t>(p[0]) << 24) |
            (static_cast<uint32_t>(p[1]) << 16) |
            (static_cast<uint32_t>(p[2]) << 8) |
            static_cast<uint32_t>(p[3]);
    }
    else
    {
        u = static_cast<uint32_t>(p[0]) |
            (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16) |
            (static_cast<uint32_t>(p[3]) << 24);
    }
    return static_cast<int32_t>(u);
}

bool ReadExactFromStream(IStream* stream, void* dst, ULONG bytes)
{
    uint8_t* out = static_cast<uint8_t*>(dst);
    ULONG total = 0;
    while (total < bytes)
    {
        ULONG chunk = 0;
        const HRESULT hr = stream->Read(out + total, bytes - total, &chunk);
        if (FAILED(hr) || chunk == 0)
            return false;
        total += chunk;
    }
    return true;
}

std::string CopyTrimmedCString(const char* src, size_t maxLen)
{
    if (!src)
        return {};
    size_t len = 0;
    while (len < maxLen && src[len] != '\0')
        ++len;
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\t' || src[len - 1] == '\r' || src[len - 1] == '\n'))
        --len;
    size_t start = 0;
    while (start < len && (src[start] == ' ' || src[start] == '\t'))
        ++start;
    return std::string(src + start, len - start);
}

DWORD ReadRegistryDwordOrDefault(const wchar_t* valueName, DWORD defaultValue)
{
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE})
    {
        DWORD value = defaultValue;
        DWORD size = sizeof(value);
        const LSTATUS status = RegGetValueW(
            root,
            L"SOFTWARE\\CR3WICCodec",
            valueName,
            RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY,
            nullptr,
            &value,
            &size);
        if (status == ERROR_SUCCESS)
            return value;
    }
    return defaultValue;
}

CodecTuning LoadCodecTuning()
{
    CodecTuning cfg;
    cfg.demosaicQuality = static_cast<int>(ReadRegistryDwordOrDefault(L"DemosaicQuality", 3));
    cfg.highlightMode = static_cast<int>(ReadRegistryDwordOrDefault(L"HighlightMode", 2));
    cfg.noAutoBright = ReadRegistryDwordOrDefault(L"NoAutoBright", 0) ? 1 : 0;
    cfg.chromaNoiseReduction = static_cast<int>(ReadRegistryDwordOrDefault(L"ChromaNoiseReduction", 0));
    cfg.fastEmbeddedThumb = (ReadRegistryDwordOrDefault(L"FastEmbeddedThumb", 0) != 0);

    const DWORD bps = ReadRegistryDwordOrDefault(L"OutputBps", 8);
    cfg.outputBps = (bps == 16) ? 16u : 8u;

    const DWORD cs = ReadRegistryDwordOrDefault(L"OutputColorSpace", 1);
    cfg.outputColorSpace = (cs >= 1 && cs <= 6) ? static_cast<int>(cs) : 1;
    return cfg;
}

WICBitmapTransformOptions MapExifOrientationToWicTransform(uint16_t exifOrient)
{
    switch (exifOrient)
    {
    case 2:
        return WICBitmapTransformFlipHorizontal;
    case 3:
        return WICBitmapTransformRotate180;
    case 4:
        return WICBitmapTransformFlipVertical;
    case 5:
        return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
    case 6:
        return WICBitmapTransformRotate90;
    case 7:
        return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal);
    case 8:
        return WICBitmapTransformRotate270;
    default:
        return WICBitmapTransformRotate0;
    }
}

WICBitmapTransformOptions MapLibRawFlipToWicTransform(int flip)
{
    switch (flip)
    {
    case 3:
        return WICBitmapTransformRotate180;
    case 5:
        return WICBitmapTransformRotate270;
    case 6:
        return WICBitmapTransformRotate90;
    default:
        return WICBitmapTransformRotate0;
    }
}

uint16_t ReadJpegFrameExifOrientation(IWICBitmapFrameDecode* frame)
{
    if (!frame)
        return 0;

    IWICMetadataQueryReader* qr = nullptr;
    if (FAILED(frame->GetMetadataQueryReader(&qr)) || !qr)
        return 0;

    PROPVARIANT pv;
    PropVariantInit(&pv);
    uint16_t orient = 0;
    if (SUCCEEDED(qr->GetMetadataByName(L"/app1/ifd/{ushort=274}", &pv)))
    {
        if (pv.vt == VT_UI2)
            orient = pv.uiVal;
        else if (pv.vt == VT_UI4)
            orient = static_cast<uint16_t>(pv.ulVal);
    }
    PropVariantClear(&pv);
    qr->Release();
    return orient;
}

bool DecodeJpegBytesToImage(const uint8_t* data, size_t size, int fallbackFlip, DecodedImageBGR& outImage)
{
    if (!data || size == 0 || size > (std::numeric_limits<DWORD>::max)())
        return false;

    ComInitGuard comGuard;
    bool ok = false;
    IWICImagingFactory* factory = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) && factory)
    {
        IWICStream* memStream = nullptr;
        if (SUCCEEDED(factory->CreateStream(&memStream)) && memStream)
        {
            if (SUCCEEDED(memStream->InitializeFromMemory(const_cast<BYTE*>(data), static_cast<DWORD>(size))))
            {
                IWICBitmapDecoder* jpegDec = nullptr;
                if (SUCCEEDED(factory->CreateDecoderFromStream(
                        memStream, &GUID_VendorMicrosoft, WICDecodeMetadataCacheOnDemand, &jpegDec)) &&
                    jpegDec)
                {
                    IWICBitmapFrameDecode* frame = nullptr;
                    if (SUCCEEDED(jpegDec->GetFrame(0, &frame)) && frame)
                    {
                        const uint16_t jpegOrient = ReadJpegFrameExifOrientation(frame);
                        IWICFormatConverter* conv = nullptr;
                        if (SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv)
                        {
                            if (SUCCEEDED(conv->Initialize(
                                    frame,
                                    GUID_WICPixelFormat24bppBGR,
                                    WICBitmapDitherTypeNone,
                                    nullptr,
                                    0.0,
                                    WICBitmapPaletteTypeCustom)))
                            {
                                IWICBitmapSource* source = conv;
                                IWICBitmapFlipRotator* rotator = nullptr;

                                const WICBitmapTransformOptions xform = (jpegOrient > 1)
                                    ? MapExifOrientationToWicTransform(jpegOrient)
                                    : (jpegOrient == 1 ? WICBitmapTransformRotate0
                                                       : MapLibRawFlipToWicTransform(fallbackFlip));

                                if (xform != WICBitmapTransformRotate0 &&
                                    SUCCEEDED(factory->CreateBitmapFlipRotator(&rotator)) && rotator &&
                                    SUCCEEDED(rotator->Initialize(conv, xform)))
                                {
                                    source = rotator;
                                }

                                UINT w = 0, h = 0;
                                if (SUCCEEDED(source->GetSize(&w, &h)) && w > 0 && h > 0)
                                {
                                    const uint64_t stride64 = static_cast<uint64_t>(w) * 3u;
                                    const uint64_t totalBytes64 = stride64 * static_cast<uint64_t>(h);
                                    if (stride64 <= (std::numeric_limits<UINT>::max)() &&
                                        totalBytes64 <= (std::numeric_limits<UINT>::max)() &&
                                        totalBytes64 <= (std::numeric_limits<size_t>::max)())
                                    {
                                        const UINT stride = static_cast<UINT>(stride64);
                                        const size_t totalBytes = static_cast<size_t>(totalBytes64);
                                        outImage.width = w;
                                        outImage.height = h;
                                        outImage.stride = stride;
                                        outImage.bytesPerPixel = 3;
                                        outImage.pixelFormat = GUID_WICPixelFormat24bppBGR;
                                        outImage.pixels.resize(totalBytes);
                                        if (SUCCEEDED(source->CopyPixels(nullptr, stride, static_cast<UINT>(totalBytes), outImage.pixels.data())))
                                        {
                                            ok = true;
                                        }
                                        else
                                        {
                                            outImage = {};
                                        }
                                    }
                                }

                                if (rotator)
                                    rotator->Release();
                            }
                            conv->Release();
                        }
                        frame->Release();
                    }
                    jpegDec->Release();
                }
            }
            memStream->Release();
        }
        factory->Release();
    }

    return ok;
}

bool TryDecodeEmbeddedJpegThumb(LibRaw& processor, DecodedImageBGR& outImage)
{
    if (processor.unpack_thumb() != LIBRAW_SUCCESS)
        return false;

    int err = 0;
    libraw_processed_image_t* thumb = processor.dcraw_make_mem_thumb(&err);
    if (!thumb)
        return false;

    bool ok = false;
    if (thumb->type == LIBRAW_IMAGE_JPEG && thumb->data_size > 0)
    {
        ok = DecodeJpegBytesToImage(thumb->data, thumb->data_size, processor.imgdata.sizes.flip, outImage);
    }

    LibRaw::dcraw_clear_mem(thumb);
    return ok;
}

template <typename SampleT>
bool CopyMemImageChannelsToBGR(const SampleT* src, SampleT* dst, uint32_t w, uint32_t h, uint32_t colors)
{
    if (colors == 1)
    {
        for (uint32_t y = 0; y < h; ++y)
        {
            const SampleT* srcRow = src + static_cast<size_t>(y) * w;
            SampleT* dstRow = dst + static_cast<size_t>(y) * w * 3u;
            for (uint32_t x = 0; x < w; ++x)
            {
                const SampleT v = srcRow[x];
                dstRow[x * 3 + 0] = v;
                dstRow[x * 3 + 1] = v;
                dstRow[x * 3 + 2] = v;
            }
        }
        return true;
    }

    if (colors >= 3)
    {
        for (uint32_t y = 0; y < h; ++y)
        {
            const SampleT* srcRow = src + static_cast<size_t>(y) * w * colors;
            SampleT* dstRow = dst + static_cast<size_t>(y) * w * 3u;
            for (uint32_t x = 0; x < w; ++x)
            {
                dstRow[x * 3 + 0] = srcRow[x * colors + 2];
                dstRow[x * 3 + 1] = srcRow[x * colors + 1];
                dstRow[x * 3 + 2] = srcRow[x * colors + 0];
            }
        }
        return true;
    }

    return false;
}

void ConfigureLibRawParams(LibRaw& processor, bool halfSize, const CodecTuning& tuning)
{
    auto& p = processor.imgdata.params;
    p.use_camera_wb = 1;
    p.use_auto_wb = 0;
    p.use_camera_matrix = 1;
    p.output_color = tuning.outputColorSpace;
    p.output_bps = (!halfSize && tuning.outputBps == 16) ? 16 : 8;

    if (tuning.outputColorSpace == 1)
    {
        p.gamm[0] = 1.0 / 2.4;
        p.gamm[1] = 12.92;
    }
    else if (tuning.outputColorSpace == 4)
    {
        p.gamm[0] = 1.0 / 1.8;
        p.gamm[1] = 0.0;
    }
    else
    {
        p.gamm[0] = 1.0 / 2.2;
        p.gamm[1] = 0.0;
    }

    p.highlight = (tuning.highlightMode >= 0 && tuning.highlightMode <= 9) ? tuning.highlightMode : 2;
    p.no_auto_bright = tuning.noAutoBright;
    p.auto_bright_thr = 0.001f;
    p.adjust_maximum_thr = 0.75f;
    p.fbdd_noiserd = (!halfSize && tuning.chromaNoiseReduction >= 0 && tuning.chromaNoiseReduction <= 2)
                         ? tuning.chromaNoiseReduction
                         : 0;
    p.half_size = halfSize ? 1 : 0;
    p.user_qual = halfSize ? 0 : tuning.demosaicQuality;
    p.four_color_rgb = 0;
    p.user_flip = -1;
}

// Allocate LibRaw (~750 KB) on the heap so Windows threadpool / RTWorkQ threads
// with tight stack limits never hit STATUS_STACK_OVERFLOW in __chkstk.
std::unique_ptr<LibRaw> CreateConfiguredLibRaw(bool halfSize, const CodecTuning& tuning)
{
    std::unique_ptr<LibRaw> processor(new (std::nothrow) LibRaw(LIBRAW_OPTIONS_NO_DATAERR_CALLBACK));
    if (processor)
        ConfigureLibRawParams(*processor, halfSize, tuning);
    return processor;
}

void ExifTagCallback(void* context, int tag, int type, int len, unsigned int ord, void* ifp, INT64 /*base*/)
{
    auto* meta = static_cast<RawMetadata*>(context);
    auto* ds = static_cast<LibRaw_abstract_datastream*>(ifp);
    if (!meta || !ds || len <= 0)
        return;

    const int baseTag = tag & 0xFFFF;
    const int ifdClass = tag >> 16;

    // IFD0 / SubIFD Copyright (0x8298)
    if (baseTag == 0x8298 && type == 2 && len > 0 && len < 256 && (ifdClass == 0x10 || ifdClass == 0))
    {
        char buf[256]{};
        if (ds->read(buf, 1, static_cast<size_t>(len)) == len)
            meta->copyright = CopyTrimmedCString(buf, static_cast<size_t>(len));
        return;
    }

    // Standard ExifIFD tags (high bits == 0 in exif_gps.cpp)
    if (ifdClass != 0)
        return;

    if (baseTag == 0x9204 && type == 10 && len == 1) // ExposureBiasValue (SRATIONAL)
    {
        uint8_t raw[8]{};
        if (ds->read(raw, 1, 8) == 8)
        {
            const int32_t num = ReadOrderedI32(raw, ord);
            const int32_t den = ReadOrderedI32(raw + 4, ord);
            if (den != 0)
            {
                meta->hasExposureBias = true;
                if (den < 0)
                {
                    meta->exposureBiasNum = (num == (std::numeric_limits<int32_t>::min)()) ? (std::numeric_limits<int32_t>::max)() : -num;
                    meta->exposureBiasDen = (den == (std::numeric_limits<int32_t>::min)()) ? (std::numeric_limits<int32_t>::max)() : -den;
                }
                else
                {
                    meta->exposureBiasNum = num;
                    meta->exposureBiasDen = den;
                }
            }
        }
    }
    else if (baseTag == 0x9209 && type == 3 && len >= 1) // Flash (SHORT)
    {
        uint8_t raw[2]{};
        if (ds->read(raw, 1, 2) == 2)
        {
            meta->hasFlash = true;
            meta->flash = ReadOrderedU16(raw, ord);
        }
    }
    else if (baseTag == 0xA403 && type == 3 && len >= 1) // WhiteBalance (SHORT)
    {
        uint8_t raw[2]{};
        if (ds->read(raw, 1, 2) == 2)
        {
            meta->hasWhiteBalance = true;
            meta->whiteBalance = ReadOrderedU16(raw, ord);
        }
    }
    else if (baseTag == 0x9291 && type == 2 && len > 0 && len < 32) // SubSecTimeOriginal (ASCII)
    {
        char buf[32]{};
        if (ds->read(buf, 1, static_cast<size_t>(len)) == len)
            meta->subSecTimeOriginal = CopyTrimmedCString(buf, static_cast<size_t>(len));
    }
}

int ExtractXmpRating(const char* xmpData, unsigned int xmpLen)
{
    if (!xmpData || xmpLen == 0)
        return -1;

    const std::string_view xml(xmpData, xmpLen);
    if (const size_t attrPos = xml.find("xmp:Rating=\""); attrPos != std::string_view::npos)
    {
        const size_t valPos = attrPos + 12;
        if (valPos < xml.size() && xml[valPos] >= '0' && xml[valPos] <= '5')
            return xml[valPos] - '0';
    }
    if (const size_t elemPos = xml.find("<xmp:Rating>"); elemPos != std::string_view::npos)
    {
        const size_t valPos = elemPos + 12;
        if (valPos < xml.size() && xml[valPos] >= '0' && xml[valPos] <= '5')
            return xml[valPos] - '0';
    }
    return -1;
}

void ExtractRawMetadata(const LibRaw& processor, const CodecTuning& tuning, RawMetadata& outMeta)
{
    const auto& idata = processor.imgdata.idata;
    const auto& other = processor.imgdata.other;
    const auto& lens = processor.imgdata.lens;
    const auto& shoot = processor.imgdata.shootinginfo;

    outMeta.make = CopyTrimmedCString(idata.make, sizeof(idata.make));
    outMeta.model = CopyTrimmedCString(idata.model, sizeof(idata.model));
    outMeta.software = CopyTrimmedCString(idata.software, sizeof(idata.software));
    outMeta.artist = CopyTrimmedCString(other.artist, sizeof(other.artist));
    outMeta.description = CopyTrimmedCString(other.desc, sizeof(other.desc));

    outMeta.lensMake = CopyTrimmedCString(lens.LensMake, sizeof(lens.LensMake));
    outMeta.lensModel = CopyTrimmedCString(lens.Lens, sizeof(lens.Lens));
    outMeta.lensSerial = CopyTrimmedCString(lens.LensSerial, sizeof(lens.LensSerial));
    outMeta.bodySerial = CopyTrimmedCString(shoot.BodySerial, sizeof(shoot.BodySerial));

    outMeta.timestamp = other.timestamp;
    outMeta.isoSpeed = other.iso_speed;
    outMeta.shutter = other.shutter;
    outMeta.aperture = other.aperture;
    outMeta.focalLen = other.focal_len;
    outMeta.focalLen35mm = lens.FocalLengthIn35mmFormat;
    outMeta.exposureProgram = shoot.ExposureProgram;
    outMeta.meteringMode = shoot.MeteringMode;
    outMeta.flip = processor.imgdata.sizes.flip;
    outMeta.exifColorSpace = (tuning.outputColorSpace == 1) ? 1 : 2;
    outMeta.rating = ExtractXmpRating(idata.xmpdata, idata.xmplen);

    if (other.parsed_gps.gpsparsed != 0)
    {
        outMeta.hasGps = true;
        for (int i = 0; i < 3; ++i)
        {
            outMeta.gpsLat[i] = other.parsed_gps.latitude[i];
            outMeta.gpsLon[i] = other.parsed_gps.longitude[i];
        }
        outMeta.gpsAltitude = other.parsed_gps.altitude;
        outMeta.gpsLatRef = other.parsed_gps.latref;
        outMeta.gpsLonRef = other.parsed_gps.longref;
        outMeta.gpsAltRef = other.parsed_gps.altref;
    }
}

HRESULT MapLibRawError(int err)
{
    switch (err)
    {
    case LIBRAW_SUCCESS:
        return S_OK;
    case LIBRAW_UNSUFFICIENT_MEMORY:
        return E_OUTOFMEMORY;
    case LIBRAW_FILE_UNSUPPORTED:
    case LIBRAW_REQUEST_FOR_NONEXISTENT_IMAGE:
    case LIBRAW_DATA_ERROR:
        return WINCODEC_ERR_BADIMAGE;
    case LIBRAW_IO_ERROR:
        return WINCODEC_ERR_STREAMREAD;
    default:
        return E_FAIL;
    }
}

class StreamPositionGuard
{
public:
    explicit StreamPositionGuard(IStream* stream) : stream_(stream)
    {
        if (stream_)
        {
            LARGE_INTEGER zero{};
            ULARGE_INTEGER cur{};
            if (SUCCEEDED(stream_->Seek(zero, STREAM_SEEK_CUR, &cur)))
            {
                savedPos_ = cur.QuadPart;
                hasSavedPos_ = true;
            }
        }
    }

    ~StreamPositionGuard()
    {
        if (stream_ && hasSavedPos_)
        {
            LARGE_INTEGER li{};
            li.QuadPart = static_cast<LONGLONG>(savedPos_);
            stream_->Seek(li, STREAM_SEEK_SET, nullptr);
        }
    }

private:
    IStream* stream_ = nullptr;
    ULONGLONG savedPos_ = 0;
    bool hasSavedPos_ = false;
};
} // namespace

bool LibRawProcessor::ProbeStream(IStream* stream)
{
    if (!stream)
        return false;

    StreamPositionGuard guard(stream);

    LARGE_INTEGER zero{};
    if (FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr)))
        return false;

    uint8_t header[16]{};
    if (!ReadExactFromStream(stream, header, 16))
        return false;

    const uint32_t ftypSize = ReadBE32(header);
    if (ftypSize < 16 || ftypSize > 65536)
        return false;
    if (std::memcmp(header + 4, "ftypcrx ", 8) != 0)
        return false;

    STATSTG stat{};
    uint64_t totalSize = 0;
    const bool hasTotalSize = SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME));
    if (hasTotalSize)
    {
        totalSize = stat.cbSize.QuadPart;
        if (ftypSize >= totalSize)
            return false;
    }

    uint64_t offset = ftypSize;
    for (int i = 0; i < 64; ++i)
    {
        if (hasTotalSize && offset + 8 > totalSize)
            return false;

        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (FAILED(stream->Seek(li, STREAM_SEEK_SET, nullptr)))
            return false;

        uint8_t boxHdr[16]{};
        if (!ReadExactFromStream(stream, boxHdr, 8))
            return false;

        const uint32_t boxSize32 = ReadBE32(boxHdr);
        const bool isMoov = (std::memcmp(boxHdr + 4, "moov", 4) == 0);

        uint64_t boxSize = boxSize32;
        if (boxSize32 == 1)
        {
            if (!ReadExactFromStream(stream, boxHdr + 8, 8))
                return false;
            boxSize = ReadBE64(boxHdr + 8);
            if (boxSize < 16)
                return false;
        }
        else if (boxSize32 != 0 && boxSize < 8)
        {
            return false;
        }

        if (isMoov)
            return true;
        if (boxSize32 == 0)
            return false;

        if (offset > (std::numeric_limits<uint64_t>::max)() - boxSize)
            return false;
        offset += boxSize;
    }

    return false;
}

HRESULT LibRawProcessor::ReadHeader(IStream* stream, RawImageInfo& outInfo)
{
    outInfo = {};
    if (!stream)
        return E_INVALIDARG;

    if (!EnsureLibRawLoaded())
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);

    try
    {
        WicIStreamDatastream datastream(stream);
        if (!datastream.valid())
            return WINCODEC_ERR_STREAMREAD;

        const CodecTuning tuning = LoadCodecTuning();
        auto processor = CreateConfiguredLibRaw(false, tuning);
        if (!processor)
            return E_OUTOFMEMORY;

        processor->set_exifparser_handler(&ExifTagCallback, &outInfo.metadata);

        int rc = processor->open_datastream(&datastream);
        if (rc != LIBRAW_SUCCESS)
            return MapLibRawError(rc);

        rc = processor->adjust_sizes_info_only();
        if (rc != LIBRAW_SUCCESS)
            return MapLibRawError(rc);

        int width = 0;
        int height = 0;
        int colors = 0;
        int bps = 0;
        processor->get_mem_image_format(&width, &height, &colors, &bps);

        if (width <= 0 || height <= 0)
            return WINCODEC_ERR_BADIMAGE;

        outInfo.width = static_cast<uint32_t>(width);
        outInfo.height = static_cast<uint32_t>(height);
        outInfo.halfWidth = (outInfo.width >= 2) ? (outInfo.width / 2u) : outInfo.width;
        outInfo.halfHeight = (outInfo.height >= 2) ? (outInfo.height / 2u) : outInfo.height;
        outInfo.outputBps = tuning.outputBps;
        outInfo.outputColorSpace = tuning.outputColorSpace;
        outInfo.fastEmbeddedThumb = tuning.fastEmbeddedThumb;
        ExtractRawMetadata(*processor, tuning, outInfo.metadata);

        // Cache location of the largest embedded JPEG preview so GetPreview() and
        // FastEmbeddedThumb can decode directly from IStream without restarting LibRaw.
        const auto& thumbs = processor->imgdata.thumbs_list;
        const int thumbCount = (std::min)(thumbs.thumbcount, LIBRAW_THUMBNAIL_MAXCOUNT);
        uint32_t bestArea = 0;
        for (int i = 0; i < thumbCount; ++i)
        {
            const auto& item = thumbs.thumblist[i];
            if (item.tformat == LIBRAW_INTERNAL_THUMBNAIL_JPEG &&
                item.toffset > 0 && item.tlength > 0 && item.tlength <= 64u * 1024u * 1024u)
            {
                const uint32_t area = static_cast<uint32_t>(item.twidth) * static_cast<uint32_t>(item.theight);
                if (outInfo.embeddedJpegLength == 0 || area >= bestArea)
                {
                    bestArea = area;
                    outInfo.embeddedJpegOffset = static_cast<uint64_t>(item.toffset);
                    outInfo.embeddedJpegLength = item.tlength;
                    outInfo.embeddedJpegFlip = (item.tflip != 0 && item.tflip != 0xFFFF)
                                                   ? static_cast<int>(item.tflip)
                                                   : processor->imgdata.sizes.flip;
                }
            }
        }

        outInfo.isValid = true;
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        outInfo = {};
        return E_OUTOFMEMORY;
    }
    catch (...)
    {
        outInfo = {};
        return E_FAIL;
    }
}

HRESULT LibRawProcessor::DecodeEmbeddedJpegFromStream(
    IStream* stream,
    uint64_t offset,
    uint32_t length,
    int fallbackFlip,
    DecodedImageBGR& outImage)
{
    outImage = {};
    if (!stream || offset == 0 || length == 0 || length > 64u * 1024u * 1024u ||
        offset > static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)()))
    {
        return E_INVALIDARG;
    }

    try
    {
        StreamPositionGuard guard(stream);

        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (FAILED(stream->Seek(li, STREAM_SEEK_SET, nullptr)))
            return WINCODEC_ERR_STREAMREAD;

        std::vector<uint8_t> jpegBytes(length);
        if (!ReadExactFromStream(stream, jpegBytes.data(), static_cast<ULONG>(length)))
            return WINCODEC_ERR_STREAMREAD;

        if (!DecodeJpegBytesToImage(jpegBytes.data(), jpegBytes.size(), fallbackFlip, outImage))
            return WINCODEC_ERR_BADIMAGE;

        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        outImage = {};
        return E_OUTOFMEMORY;
    }
    catch (...)
    {
        outImage = {};
        return E_FAIL;
    }
}

HRESULT LibRawProcessor::DecodeToImage(IStream* stream, CR3DecodeMode mode, DecodedImageBGR& outImage)
{
    outImage = {};
    if (!stream)
        return E_INVALIDARG;

    if (!EnsureLibRawLoaded())
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);

    try
    {
        WicIStreamDatastream datastream(stream);
        if (!datastream.valid())
            return WINCODEC_ERR_STREAMREAD;

        const bool halfSize = (mode != CR3DecodeMode::FullRaw);
        const CodecTuning tuning = LoadCodecTuning();
        auto processor = CreateConfiguredLibRaw(halfSize, tuning);
        if (!processor)
            return E_OUTOFMEMORY;

        int rc = processor->open_datastream(&datastream);
        if (rc != LIBRAW_SUCCESS)
            return MapLibRawError(rc);

        const bool tryEmbedded = (mode == CR3DecodeMode::PreviewJpeg) ||
                                 (mode == CR3DecodeMode::HalfSizeRaw && tuning.fastEmbeddedThumb);
        if (tryEmbedded)
        {
            if (TryDecodeEmbeddedJpegThumb(*processor, outImage))
            {
                processor->recycle();
                return S_OK;
            }
        }

        rc = processor->unpack();
        if (rc != LIBRAW_SUCCESS)
            return MapLibRawError(rc);

        rc = processor->dcraw_process();
        if (rc != LIBRAW_SUCCESS)
            return MapLibRawError(rc);

        int width = 0;
        int height = 0;
        int colors = 0;
        int bps = 0;
        processor->get_mem_image_format(&width, &height, &colors, &bps);

        if (width <= 0 || height <= 0 || (bps != 8 && bps != 16))
            return WINCODEC_ERR_BADIMAGE;

        const uint32_t w = static_cast<uint32_t>(width);
        const uint32_t h = static_cast<uint32_t>(height);
        const uint32_t bytesPerChannel = (bps == 16) ? 2u : 1u;
        const uint32_t bpp = 3u * bytesPerChannel;
        const uint64_t stride64 = static_cast<uint64_t>(w) * bpp;
        if (stride64 == 0 || stride64 > static_cast<uint64_t>((std::numeric_limits<int>::max)()))
            return WINCODEC_ERR_BADIMAGE;

        const uint32_t stride = static_cast<uint32_t>(stride64);
        if (static_cast<uint64_t>(h) > (std::numeric_limits<size_t>::max)() / stride)
            return E_OUTOFMEMORY;
        const size_t totalBytes = static_cast<size_t>(stride) * static_cast<size_t>(h);

        outImage.width = w;
        outImage.height = h;
        outImage.stride = stride;
        outImage.bytesPerPixel = bpp;
        outImage.pixelFormat = (bps == 16) ? GUID_WICPixelFormat48bppBGR : GUID_WICPixelFormat24bppBGR;
        outImage.pixels.resize(totalBytes);

        if (colors == 3)
        {
            rc = processor->copy_mem_image(outImage.pixels.data(), static_cast<int>(stride), 1 /* BGR */);
            if (rc != LIBRAW_SUCCESS)
                return MapLibRawError(rc);
        }
        else
        {
            libraw_processed_image_t* img = processor->dcraw_make_mem_image(&rc);
            if (!img)
                return MapLibRawError(rc != LIBRAW_SUCCESS ? rc : LIBRAW_UNSPECIFIED_ERROR);

            const bool copied = (bps == 8)
                ? CopyMemImageChannelsToBGR<uint8_t>(img->data, outImage.pixels.data(), w, h, static_cast<uint32_t>(img->colors))
                : CopyMemImageChannelsToBGR<uint16_t>(
                      reinterpret_cast<const uint16_t*>(img->data),
                      reinterpret_cast<uint16_t*>(outImage.pixels.data()),
                      w,
                      h,
                      static_cast<uint32_t>(img->colors));

            LibRaw::dcraw_clear_mem(img);
            if (!copied)
                return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
        }

        processor->recycle();
        return S_OK;
    }
    catch (const std::bad_alloc&)
    {
        outImage = {};
        return E_OUTOFMEMORY;
    }
    catch (...)
    {
        outImage = {};
        return E_FAIL;
    }
}
