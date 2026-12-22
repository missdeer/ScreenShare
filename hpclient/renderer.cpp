#include "renderer.h"
#include <d3d10.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cstdio>
#define FFNV_LOAD_FUNC(path) LoadLibraryExA(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)
#define FFNV_SYM_FUNC(lib, sym) GetProcAddress(lib, sym)
#define FFNV_FREE_FUNC(lib) FreeLibrary(lib)
#include <ffnvcodec/dynlink_loader.h>
extern "C"
{
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
#include <libavutil/pixdesc.h>
}

static const char shader[] = R"(
struct Vertex { float4 pos : SV_POSITION; float2 uv : TEXCOORD; };
Vertex vertex(uint id : SV_VertexID) {
    Vertex v;
    v.uv = float2((id << 1) & 2, id & 2);
    v.pos = float4(v.uv * float2(2,-2) + float2(-1,1), 0, 1);
    return v;
}
Texture2D<float4> Y : register(t0);
Texture2D<float> V : register(t2);
Texture2D<float2> U : register(t1);
SamplerState linearClamp : register(s0);
cbuffer Color { float4 ranges; float4 matrixUV; float planes; };
float4 pixel(Vertex v) : SV_TARGET {
    float4 sampleY = Y.Sample(linearClamp,v.uv);
    // AYUV is stored in V, U, Y, A byte order.
    float y = (planes == 1 ? sampleY.b : sampleY.r) * ranges.x + ranges.y;
    float2 uv = planes == 1 ? sampleY.gr : U.Sample(linearClamp,v.uv);
    if (planes == 3) uv.y = V.Sample(linearClamp,v.uv);
    uv = uv * ranges.z + ranges.w;
    return float4(y + matrixUV.x * uv.y, y + dot(matrixUV.yz,uv), y + matrixUV.w * uv.x, 1);
}
)";

#define CHECK_HR(call)                                                                                                 \
    do                                                                                                                 \
    {                                                                                                                  \
        HRESULT hr_ = (call);                                                                                          \
        if (FAILED(hr_))                                                                                               \
            return hr_;                                                                                                \
    } while (0)

Renderer::~Renderer()
{
    unregisterPlanes();
    av_buffer_unref(&hwDevice);
    cuda_free_functions(&cu);
}

HRESULT Renderer::init(HWND window, HwDec mode)
{
    DXGI_SWAP_CHAIN_DESC desc = {};
    desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.OutputWindow = window;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    auto create = [&](IDXGIAdapter* adapter, UINT flags = 0)
    {
        return D3D11CreateDeviceAndSwapChain(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                                             nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &desc, &swap, &device, nullptr,
                                             &context);
    };
    // Match the DXGI adapter to the CUDA ordinal even on hybrid graphics systems.
    Ptr<IDXGIFactory1> factory;
    if (mode != HwDec::Software)
    {
        CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    }
    if (factory && (mode == HwDec::Auto || mode == HwDec::Nvdec) &&
        av_hwdevice_find_type_by_name("cuda") != AV_HWDEVICE_TYPE_NONE && cuda_load_functions(&cu, nullptr) == 0 &&
        cu->cuInit(0) == CUDA_SUCCESS)
    {
        Ptr<IDXGIAdapter1> adapter;
        for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i)
        {
            CUdevice id;
            if (cu->cuD3D11GetDevice(&id, adapter.Get()) != CUDA_SUCCESS)
            {
                continue;
            }
            char ordinal[16];
            snprintf(ordinal, sizeof ordinal, "%d", id);
            if (av_hwdevice_ctx_create(&hwDevice, AV_HWDEVICE_TYPE_CUDA, ordinal, nullptr, 0) < 0)
            {
                continue;
            }
            if (SUCCEEDED(create(adapter.Get())))
            {
                char name[128] = {};
                cu->cuDeviceGetName(name, sizeof name, id);
                fprintf(stderr, "[d3d11] CUDA device %d: %s\n", id, name);
                break;
            }
            av_buffer_unref(&hwDevice);
        }
    }
    if (factory && !hwDevice && (mode == HwDec::Auto || mode == HwDec::Qsv))
    {
        Ptr<IDXGIAdapter1> adapter;
        for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i)
        {
            DXGI_ADAPTER_DESC1 info{};
            if (SUCCEEDED(adapter->GetDesc1(&info)) && info.VendorId == 0x8086 &&
                SUCCEEDED(create(adapter.Get(), D3D11_CREATE_DEVICE_VIDEO_SUPPORT)))
            {
                // oneVPL and the UI share the immediate context on separate threads.
                Ptr<ID3D10Multithread> threads;
                if (SUCCEEDED(device.As(&threads)))
                {
                    threads->SetMultithreadProtected(TRUE);
                    useQsv = true;
                }
                break;
            }
        }
    }
    if (!device)
    {
        CHECK_HR(create(nullptr));
    }
    Ptr<IDXGIFactory> swapFactory;
    CHECK_HR(swap->GetParent(IID_PPV_ARGS(&swapFactory)));
    CHECK_HR(swapFactory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER));
    Ptr<ID3DBlob> code, errors;
    auto compile = [&](const char* entry, const char* profile)
    {
        HRESULT hr = D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, entry, profile,
                                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
        if (errors)
        {
            fprintf(stderr, "[d3d11] %s\n", (const char*)errors->GetBufferPointer());
        }
        return hr;
    };
    CHECK_HR(compile("vertex", "vs_4_0"));
    CHECK_HR(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs));
    CHECK_HR(compile("pixel", "ps_4_0"));
    CHECK_HR(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ps));
    CD3D11_SAMPLER_DESC sd(D3D11_DEFAULT);
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.MinLOD = sd.MaxLOD = 0;
    CHECK_HR(device->CreateSamplerState(&sd, &sampler));
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 12 * sizeof(float);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    CHECK_HR(device->CreateBuffer(&bd, nullptr, &constants));
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs.Get(), nullptr, 0);
    context->PSSetShader(ps.Get(), nullptr, 0);
    context->PSSetSamplers(0, 1, sampler.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
    return S_OK;
}

static CUcontext cudaContext(AVBufferRef* device)
{
    auto* ctx = reinterpret_cast<AVHWDeviceContext*>(device->data);
    return static_cast<AVCUDADeviceContext*>(ctx->hwctx)->cuda_ctx;
}

bool Renderer::unregisterPlanes()
{
    if (!registered[0] && !registered[1] && !registered[2])
    {
        return true;
    }
    if (cu->cuCtxPushCurrent(cudaContext(hwDevice)) != CUDA_SUCCESS)
    {
        return false;
    }
    bool ok = true;
    for (auto& resource : registered)
    {
        if (resource && cu->cuGraphicsUnregisterResource(resource) != CUDA_SUCCESS)
        {
            ok = false;
            continue;
        }
        resource = nullptr;
    }
    CUcontext previous;
    return cu->cuCtxPopCurrent(&previous) == CUDA_SUCCESS && ok;
}

bool Renderer::copyCuda(const AVFrame& frame, int count)
{
    CUresult status = cu->cuCtxPushCurrent(cudaContext(hwDevice));
    if (status != CUDA_SUCCESS)
    {
        return false;
    }
    bool first = !registered[0];
    if (first)
    {
        for (int i = 0; i < count && status == CUDA_SUCCESS; ++i)
        {
            status =
                cu->cuGraphicsD3D11RegisterResource(&registered[i], planes[i].Get(), CU_GRAPHICS_REGISTER_FLAGS_NONE);
        }
    }
    if (status == CUDA_SUCCESS)
    {
        status = cu->cuGraphicsMapResources(count, registered, nullptr);
    }
    if (status == CUDA_SUCCESS)
    {
        const auto* desc = av_pix_fmt_desc_get((AVPixelFormat)format);
        for (int i = 0; i < count && status == CUDA_SUCCESS; ++i)
        {
            D3D11_TEXTURE2D_DESC td;
            planes[i]->GetDesc(&td);
            CUDA_MEMCPY2D copy = {
                0,
                0,
                CU_MEMORYTYPE_DEVICE,
                nullptr,
                reinterpret_cast<CUdeviceptr>(frame.data[i]),
                nullptr,
                size_t(frame.linesize[i]),
                0,
                0,
                CU_MEMORYTYPE_ARRAY,
            };
            copy.WidthInBytes = size_t(td.Width) * desc->comp[i].step;
            copy.Height = td.Height;
            status = cu->cuGraphicsSubResourceGetMappedArray(&copy.dstArray, registered[i], 0, 0);
            if (status == CUDA_SUCCESS)
            {
                status = cu->cuMemcpy2D(&copy);
            }
        }
        CUresult unmap = cu->cuGraphicsUnmapResources(count, registered, nullptr);
        if (status == CUDA_SUCCESS)
        {
            status = unmap;
        }
    }
    CUcontext previous;
    const CUresult pop = cu->cuCtxPopCurrent(&previous);
    if (status == CUDA_SUCCESS)
    {
        status = pop;
    }
    if (status != CUDA_SUCCESS)
    {
        fprintf(stderr, "[d3d11] CUDA interop error %d\n", (int)status);
    }
    else if (first)
    {
        fprintf(stderr, "[d3d11] CUDA -> D3D11 GPU copy active (%d planes)\n", count);
    }
    return status == CUDA_SUCCESS;
}

HRESULT Renderer::draw(HWND window, const AVFrame& f)
{
    if (f.width <= 0 || f.height <= 0)
    {
        return E_INVALIDARG;
    }
    RECT rc;
    if (!GetClientRect(window, &rc) || rc.right <= 0 || rc.bottom <= 0)
    {
        return S_FALSE;
    }
    if (width != rc.right || height != rc.bottom || !target)
    {
        context->OMSetRenderTargets(0, nullptr, nullptr);
        target.Reset();
        CHECK_HR(swap->ResizeBuffers(0, rc.right, rc.bottom, DXGI_FORMAT_UNKNOWN, 0));
        Ptr<ID3D11Texture2D> back;
        CHECK_HR(swap->GetBuffer(0, IID_PPV_ARGS(&back)));
        CHECK_HR(device->CreateRenderTargetView(back.Get(), nullptr, &target));
        width = rc.right;
        height = rc.bottom;
    }
    const bool gpu = f.format == AV_PIX_FMT_CUDA;
    const bool ayuv = f.format == AV_PIX_FMT_D3D11;
    if (ayuv && (!useQsv || !f.data[0]))
    {
        return E_INVALIDARG;
    }
    if (gpu && (!hwDevice || !f.hw_frames_ctx))
    {
        return E_INVALIDARG;
    }
    AVPixelFormat layout =
        gpu ? reinterpret_cast<AVHWFramesContext*>(f.hw_frames_ctx->data)->sw_format : (AVPixelFormat)f.format;
    const auto* desc = av_pix_fmt_desc_get(ayuv ? AV_PIX_FMT_VUYX : layout);
    if (!desc || desc->nb_components != 3 || (!ayuv && desc->comp[1].plane != 1) ||
        (desc->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_BE)))
    {
        return E_INVALIDARG;
    }
    int count = desc->comp[2].plane + 1;
    if (!ayuv && count != 2 && count != 3)
    {
        return E_INVALIDARG;
    }
    int depth = desc->comp[0].depth;
    if (depth != 8 && depth != 10 && depth != 12)
    {
        return E_INVALIDARG;
    }
    if (f.width != frameW || f.height != frameH || layout != format)
    {
        if (!unregisterPlanes())
        {
            return E_FAIL;
        }
        D3D11_TEXTURE2D_DESC td = {};
        td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        for (int i = 0; i < count; ++i)
        {
            bool uv = count == 2 && i == 1;
            td.Format = depth == 8 ? (uv ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8_UNORM)
                                   : (uv ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R16_UNORM);
            int sx = i ? desc->log2_chroma_w : 0, sy = i ? desc->log2_chroma_h : 0;
            td.Width = (f.width + (1 << sx) - 1) >> sx;
            td.Height = (f.height + (1 << sy) - 1) >> sy;
            if (ayuv)
            {
                td.Format = DXGI_FORMAT_AYUV;
            }
            CHECK_HR(device->CreateTexture2D(&td, nullptr, &planes[i]));
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipLevels = 1;
            CHECK_HR(device->CreateShaderResourceView(planes[i].Get(), ayuv ? &view : nullptr, &views[i]));
        }
        frameW = f.width;
        frameH = f.height;
        format = layout;
    }
    if (ayuv)
    {
        auto* texture = reinterpret_cast<ID3D11Texture2D*>(f.data[0]);
        UINT x = UINT(f.crop_left), y = UINT(f.crop_top);
        D3D11_BOX box = {x, y, 0, x + UINT(frameW), y + UINT(frameH), 1};
        context->CopySubresourceRegion(planes[0].Get(), 0, 0, 0, 0, texture, 0, &box);
    }
    for (int i = 0; !ayuv && i < count; ++i)
    {
        if (!f.data[i] || f.linesize[i] <= 0)
        {
            return E_INVALIDARG;
        }
        if (!gpu)
        {
            context->UpdateSubresource(planes[i].Get(), 0, nullptr, f.data[i], f.linesize[i], 0);
        }
    }
    if (gpu && (interopFailed || !copyCuda(f, count)))
    {
        if (!interopFailed)
        {
            fprintf(stderr, "[d3d11] using host transfer for NVDEC frames\n");
            if (!unregisterPlanes())
            {
                return E_FAIL;
            }
            interopFailed = true;
        }
        AVFrame* host = av_frame_alloc();
        if (!host)
        {
            return E_OUTOFMEMORY;
        }
        HRESULT hr = E_FAIL;
        if (av_hwframe_transfer_data(host, &f, 0) >= 0 && av_frame_copy_props(host, &f) >= 0)
        {
            hr = draw(window, *host);
        }
        av_frame_free(&host);
        return hr;
    }
    // Undo UNORM sampling and apply the stream's range before YCbCr conversion.
    bool full = f.color_range == AVCOL_RANGE_JPEG;
    float unit = float(1 << (depth - 8)), maxCode = float((1 << depth) - 1);
    float texMax = (depth == 8 ? 255.f : 65535.f) / (1 << desc->comp[0].shift);
    float yRange = full ? maxCode : 219 * unit, uvRange = full ? maxCode : 224 * unit;
    float kr = .2126f, kb = .0722f;
    if (f.colorspace == AVCOL_SPC_BT470BG || f.colorspace == AVCOL_SPC_SMPTE170M)
    {
        kr = .299f;
        kb = .114f;
    }
    else if (f.colorspace == AVCOL_SPC_BT2020_NCL)
    {
        kr = .2627f;
        kb = .0593f;
    }
    float kg = 1 - kr - kb;
    float color[] = {texMax / yRange,
                     full ? 0.f : -16 * unit / yRange,
                     texMax / uvRange,
                     -128 * unit / uvRange,
                     2 * (1 - kr),
                     -2 * kb * (1 - kb) / kg,
                     -2 * kr * (1 - kr) / kg,
                     2 * (1 - kb),
                     float(count),
                     0,
                     0,
                     0};
    context->UpdateSubresource(constants.Get(), 0, nullptr, color, 0, 0);
    float scale = std::min(float(width) / frameW, float(height) / frameH);
    float w = frameW * scale, h = frameH * scale;
    vp = {(width - w) / 2, (height - h) / 2, w, h, 0, 1};
    context->RSSetViewports(1, &vp);
    context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
    const float black[] = {0, 0, 0, 1};
    context->ClearRenderTargetView(target.Get(), black);
    ID3D11ShaderResourceView* inputs[] = {views[0].Get(), count >= 2 ? views[1].Get() : nullptr,
                                         count == 3 ? views[2].Get() : nullptr};
    context->PSSetShaderResources(0, 3, inputs);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* empty[3] = {};
    context->PSSetShaderResources(0, 3, empty);
    return swap->Present(1, 0);
}
