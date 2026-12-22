#include "qsv.h"
#include <d3d11.h>
#include <vpl/mfxdispatcher.h>
#include <vpl/mfxvideo.h>
#include <cstdio>
extern "C"
{
#include <libavutil/frame.h>
}

struct QsvDecoder
{
    HMODULE module = LoadLibraryExW(L"libvpl.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    mfxLoader loader = nullptr;
    mfxSession session = nullptr;
    mfxExtVideoSignalInfo signal{};

#define VPL_PROC(name)                                                                                                 \
    decltype(&::name) name = module ? reinterpret_cast<decltype(&::name)>(GetProcAddress(module, #name)) : nullptr
    VPL_PROC(MFXLoad);
    VPL_PROC(MFXUnload);
    VPL_PROC(MFXCreateConfig);
    VPL_PROC(MFXSetConfigFilterProperty);
    VPL_PROC(MFXCreateSession);
    VPL_PROC(MFXClose);
    VPL_PROC(MFXQueryVersion);
    VPL_PROC(MFXVideoCORE_SetHandle);
    VPL_PROC(MFXVideoDECODE_DecodeHeader);
    VPL_PROC(MFXVideoDECODE_Init);
    VPL_PROC(MFXVideoDECODE_DecodeFrameAsync);
    VPL_PROC(MFXVideoCORE_SyncOperation);
#undef VPL_PROC

    ~QsvDecoder()
    {
        if (session)
        {
            MFXClose(session);
        }
        if (loader)
        {
            MFXUnload(loader);
        }
        if (module)
        {
            FreeLibrary(module);
        }
    }

    bool init(ID3D11Device* device, mfxBitstream bs)
    {
        if (!MFXLoad || !MFXUnload || !MFXCreateConfig || !MFXSetConfigFilterProperty || !MFXCreateSession ||
            !MFXClose || !MFXQueryVersion || !MFXVideoCORE_SetHandle || !MFXVideoDECODE_DecodeHeader ||
            !MFXVideoDECODE_Init || !MFXVideoDECODE_DecodeFrameAsync || !MFXVideoCORE_SyncOperation)
        {
            fprintf(stderr, "[dec] system oneVPL dispatcher unavailable\n");
            return false;
        }
        loader = MFXLoad();
        if (!loader)
        {
            return false;
        }
        auto require = [&](const char* property, mfxU32 value)
        {
            mfxConfig config = MFXCreateConfig(loader);
            mfxVariant filter{};
            filter.Type = MFX_VARIANT_TYPE_U32;
            filter.Data.U32 = value;
            return config &&
                   MFXSetConfigFilterProperty(config, reinterpret_cast<const mfxU8*>(property), filter) == MFX_ERR_NONE;
        };
        mfxVersion version{};
        if (!require("mfxImplDescription.Impl", MFX_IMPL_TYPE_HARDWARE) ||
            !require("mfxImplDescription.AccelerationMode", MFX_ACCEL_MODE_VIA_D3D11) ||
            MFXCreateSession(loader, 0, &session) != MFX_ERR_NONE ||
            MFXQueryVersion(session, &version) != MFX_ERR_NONE || version.Major < 2)
        {
            fprintf(stderr, "[dec] oneVPL 2.x session unavailable\n");
            return false;
        }
        mfxStatus status = MFXVideoCORE_SetHandle(session, MFX_HANDLE_D3D11_DEVICE, device);
        if (status != MFX_ERR_NONE)
        {
            fprintf(stderr, "[dec] oneVPL D3D11 device error %d\n", status);
            return false;
        }
        mfxVideoParam params{};
        params.mfx.CodecId = MFX_CODEC_HEVC;
        signal.Header = {MFX_EXTBUFF_VIDEO_SIGNAL_INFO, sizeof(signal)};
        mfxExtBuffer* ext = &signal.Header;
        params.ExtParam = &ext;
        params.NumExtParam = 1;
        const auto& info = params.mfx.FrameInfo;
        status = MFXVideoDECODE_DecodeHeader(session, &bs, &params);
        if (status < 0 || info.FourCC != MFX_FOURCC_AYUV || !info.Width || !info.Height ||
            uint64_t(info.Width) * info.Height > 8192ULL * 8192)
        {
            fprintf(stderr, "[dec] oneVPL expected AYUV HEVC, header status %d, format %08x\n", status, info.FourCC);
            return false;
        }
        params.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;
        params.AsyncDepth = 1;
        params.ExtParam = nullptr;
        params.NumExtParam = 0;
        status = MFXVideoDECODE_Init(session, &params);
        if (status != MFX_ERR_NONE)
        {
            fprintf(stderr, "[dec] oneVPL decoder init status %d\n", status);
            return false;
        }
        fprintf(stderr, "[dec] oneVPL %u.%u QSV ready, AYUV %ux%u\n", version.Major, version.Minor, info.CropW,
                info.CropH);
        return true;
    }
};

bool decode_qsv(std::shared_ptr<QsvDecoder>& decoder, ID3D11Device* device, uint8_t* data, uint32_t size,
                std::shared_ptr<AVFrame>& output)
{
    mfxBitstream bs{};
    bs.Data = data;
    bs.DataLength = bs.MaxLength = size;
    bs.DataFlag = MFX_BITSTREAM_COMPLETE_FRAME;
    mfxFrameSurface1* surface = nullptr;
    mfxSyncPoint sync = nullptr;
    bool restarted = false;
    for (int retry = 0;; ++retry)
    {
        if (!decoder)
        {
            decoder = std::make_shared<QsvDecoder>();
            if (!decoder->init(device, bs))
            {
                return false;
            }
        }
        mfxStatus status = decoder->MFXVideoDECODE_DecodeFrameAsync(decoder->session, &bs, nullptr, &surface, &sync);
        // A repeated SPS can consume only the headers, leaving the slice in this access unit.
        if (status == MFX_WRN_VIDEO_PARAM_CHANGED && !sync && bs.DataLength && retry < 20)
        {
            continue;
        }
        if (status == MFX_WRN_DEVICE_BUSY && retry < 20)
        {
            Sleep(1);
            continue;
        }
        if (status == MFX_ERR_MORE_DATA)
        {
            return true;
        }
        if (status == MFX_ERR_INCOMPATIBLE_VIDEO_PARAM && !restarted)
        {
            // DesktopSize can introduce a larger SPS. Replay the same access unit in a fresh session.
            decoder.reset();
            restarted = true;
            bs.DataOffset = 0;
            bs.DataLength = size;
            continue;
        }
        if (status < 0 || !surface || !sync)
        {
            fprintf(stderr, "[dec] QSV decode error %d\n", status);
            return false;
        }
        break;
    }
    // The UI can still be drawing the old surface while the decoder changes resolution.
    std::shared_ptr<AVFrame> frame(av_frame_alloc(),
                                   [decoder, surface](AVFrame* f)
                                   {
                                       surface->FrameInterface->Release(surface);
                                       av_frame_free(&f);
                                   });
    mfxHDL handle = nullptr;
    mfxResourceType type{};
    if (!frame || decoder->MFXVideoCORE_SyncOperation(decoder->session, sync, 1000) != MFX_ERR_NONE ||
        surface->FrameInterface->GetNativeHandle(surface, &handle, &type) != MFX_ERR_NONE ||
        type != MFX_RESOURCE_DX11_TEXTURE || !handle)
    {
        return false;
    }
    const auto& info = surface->Info;
    D3D11_TEXTURE2D_DESC desc{};
    static_cast<ID3D11Texture2D*>(handle)->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_AYUV || desc.ArraySize != 1 || !info.CropW || !info.CropH ||
        UINT(info.CropX) + info.CropW > desc.Width || UINT(info.CropY) + info.CropH > desc.Height)
    {
        return false;
    }
    frame->format = AV_PIX_FMT_D3D11;
    frame->data[0] = static_cast<uint8_t*>(handle);
    frame->width = info.CropW;
    frame->height = info.CropH;
    frame->crop_left = info.CropX;
    frame->crop_top = info.CropY;
    frame->color_range = decoder->signal.VideoFullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    if (decoder->signal.ColourDescriptionPresent)
    {
        frame->colorspace = AVColorSpace(decoder->signal.MatrixCoefficients);
    }
    output = std::move(frame);
    return true;
}
