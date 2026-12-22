#pragma once
#include <d3d11.h>
#include <wrl/client.h>
#include <ffnvcodec/dynlink_cuda.h>

struct AVFrame;
struct AVBufferRef;
struct CudaFunctions;

enum class HwDec
{
    Auto,
    Nvdec,
    Qsv,
    D3d11va,
    D3d12va,
    Dxva2,
    Amf,
    Software
};

class Renderer
{
  public:
    Renderer() = default;
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    ~Renderer();
    HRESULT init(HWND window, HwDec mode);
    HRESULT draw(HWND window, const AVFrame& frame);
    const D3D11_VIEWPORT& viewport() const
    {
        return vp;
    }
    AVBufferRef* cudaDevice() const
    {
        return hwDevice;
    }
    ID3D11Device* qsvDevice() const
    {
        return useQsv ? device.Get() : nullptr;
    }

  private:
    bool copyCuda(const AVFrame& frame, int count);
    bool unregisterPlanes();
    CudaFunctions* cu = nullptr;
    AVBufferRef* hwDevice = nullptr;
    CUgraphicsResource registered[3] = {};
    bool interopFailed = false;
    bool useQsv = false;
    template <class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11Device> device;
    Ptr<ID3D11DeviceContext> context;
    Ptr<IDXGISwapChain> swap;
    Ptr<ID3D11RenderTargetView> target;
    Ptr<ID3D11VertexShader> vs;
    Ptr<ID3D11PixelShader> ps;
    Ptr<ID3D11SamplerState> sampler;
    Ptr<ID3D11Buffer> constants;
    Ptr<ID3D11Texture2D> planes[3];
    Ptr<ID3D11ShaderResourceView> views[3];
    int width = 0, height = 0;
    D3D11_VIEWPORT vp{};
    int frameW = 0, frameH = 0, format = -1;
};
