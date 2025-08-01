#include "SwapChainPresenter.h"
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

// Not all SDKs expose it; define if missing.
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x11
#endif
#ifndef WDA_MONITOR
#define WDA_MONITOR 0x1
#endif

// Simple fullscreen quad VS/PS
static const char* kVS =
"struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };"
"struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };"
"VSOut main(VSIn i){ VSOut o; o.pos=float4(i.pos,0,1); o.uv=i.uv; return o; }";

static const char* kPS_SAMPLE =
"Texture2D tex : register(t0);"
"SamplerState samp : register(s0);"
"struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };"
"float4 main(VSOut IN) : SV_TARGET {"
"   return tex.Sample(samp, IN.uv);"
"}";

struct QuadVertex
{
    float pos[2];
    float uv[2];
};

static void LogIfFailed(const char* what, HRESULT hr)
{
    if (FAILED(hr))
        std::printf("%s failed: 0x%08lX\n", what, (unsigned long)hr);
}

HRESULT SwapChainPresenter::Initialize(ID3D11Device* device,
    ID3D11DeviceContext* context,
    UINT width, UINT height)
{
    m_device = device;
    m_context = context;
    m_width = width;
    m_height = height;

    // Window
    WNDCLASS wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = L"RAISE2xPreview";
    RegisterClass(&wc);

    m_hwnd = CreateWindow(wc.lpszClassName, L"RAISE2x Preview",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
        width, height, nullptr, nullptr, wc.hInstance, nullptr);
    if (!m_hwnd) return E_FAIL;

    // Exclude preview window from screen capture to avoid recursive capture.
    BOOL ok = SetWindowDisplayAffinity(m_hwnd, WDA_EXCLUDEFROMCAPTURE);
    if (!ok)
    {
        DWORD err = GetLastError();
        std::printf("SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) failed: %lu. Trying WDA_MONITOR...\n", err);
        (void)SetWindowDisplayAffinity(m_hwnd, WDA_MONITOR);
    }

    // Factory / swap chain
    ComPtr<IDXGIDevice>  dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory2;

    HRESULT hr = m_device.As(&dxgiDevice);
    LogIfFailed("device.As<IDXGIDevice>", hr);
    if (FAILED(hr)) return hr;

    hr = dxgiDevice->GetAdapter(&adapter);
    LogIfFailed("IDXGIDevice::GetAdapter", hr);
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIFactory1> factory1;
    hr = adapter->GetParent(IID_PPV_ARGS(&factory1));
    LogIfFailed("IDXGIAdapter::GetParent(factory1)", hr);
    if (FAILED(hr)) return hr;

    hr = factory1.As(&factory2);
    LogIfFailed("factory1.As<IDXGIFactory2>", hr);
    if (FAILED(hr)) return hr;

    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = width;
    scd.Height = height;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    hr = factory2->CreateSwapChainForHwnd(m_device.Get(), m_hwnd, &scd, nullptr, nullptr, &m_swapchain);
    LogIfFailed("CreateSwapChainForHwnd", hr);
    if (FAILED(hr)) return hr;

    // RTV
    ComPtr<ID3D11Texture2D> backBuf;
    hr = m_swapchain->GetBuffer(0, IID_PPV_ARGS(&backBuf));
    LogIfFailed("GetBuffer(0)", hr);
    if (FAILED(hr)) return hr;

    hr = m_device->CreateRenderTargetView(backBuf.Get(), nullptr, &m_rtv);
    LogIfFailed("CreateRenderTargetView", hr);
    if (FAILED(hr)) return hr;

    // Shaders
    ComPtr<ID3DBlob> vsBlob, psBlob, err;

    hr = D3DCompile(kVS, std::strlen(kVS), nullptr, nullptr, nullptr,
        "main", "vs_5_0", 0, 0, &vsBlob, &err);
    if (FAILED(hr))
    {
        if (err) std::printf("VS compile error: %s\n", (const char*)err->GetBufferPointer());
        return hr;
    }

    hr = D3DCompile(kPS_SAMPLE, std::strlen(kPS_SAMPLE), nullptr, nullptr, nullptr,
        "main", "ps_5_0", 0, 0, &psBlob, &err);
    if (FAILED(hr))
    {
        if (err) std::printf("PS(sample) compile error: %s\n", (const char*)err->GetBufferPointer());
        return hr;
    }

    hr = m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_vs);
    LogIfFailed("CreateVertexShader", hr);
    if (FAILED(hr)) return hr;

    hr = m_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_psSample);
    LogIfFailed("CreatePixelShader(sample)", hr);
    if (FAILED(hr)) return hr;

    // Input layout
    D3D11_INPUT_ELEMENT_DESC ilDesc[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,    0, offsetof(QuadVertex, pos), D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, offsetof(QuadVertex, uv),  D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    hr = m_device->CreateInputLayout(ilDesc, _countof(ilDesc),
        vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &m_il);
    LogIfFailed("CreateInputLayout", hr);
    if (FAILED(hr)) return hr;

    // Fullscreen quad VB
    QuadVertex quad[4] = {
        { {-1.0f,-1.0f}, {0.0f,1.0f} },
        { { 1.0f,-1.0f}, {1.0f,1.0f} },
        { {-1.0f, 1.0f}, {0.0f,0.0f} },
        { { 1.0f, 1.0f}, {1.0f,0.0f} },
    };
    D3D11_BUFFER_DESC bd{};
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.ByteWidth = sizeof(quad);
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA srd{ quad };
    hr = m_device->CreateBuffer(&bd, &srd, &m_vb);
    LogIfFailed("CreateBuffer(VB)", hr);
    if (FAILED(hr)) return hr;

    // Sampler
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    hr = m_device->CreateSamplerState(&sd, &m_sampler);
    LogIfFailed("CreateSamplerState", hr);
    if (FAILED(hr)) return hr;

    // Rasterizer no-cull
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    hr = m_device->CreateRasterizerState(&rd, &m_rsNoCull);
    LogIfFailed("CreateRasterizerState", hr);
    if (FAILED(hr)) return hr;

    ShowWindow(m_hwnd, SW_SHOW);
    return S_OK;
}

HRESULT SwapChainPresenter::Present(ID3D11ShaderResourceView* srcSRV, bool vsync)
{
    // Set viewport
    D3D11_VIEWPORT vp{};
    vp.Width = (float)m_width;
    vp.Height = (float)m_height;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    m_context->RSSetViewports(1, &vp);
    m_context->RSSetState(m_rsNoCull.Get());

    // Bind RT
    float clear[4] = { 0,0,0,1 };
    m_context->ClearRenderTargetView(m_rtv.Get(), clear);
    m_context->OMSetRenderTargets(1, m_rtv.GetAddressOf(), nullptr);

    // IA
    UINT stride = sizeof(QuadVertex), offset = 0;
    m_context->IASetVertexBuffers(0, 1, m_vb.GetAddressOf(), &stride, &offset);
    m_context->IASetInputLayout(m_il.Get());
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

    // VS/PS
    m_context->VSSetShader(m_vs.Get(), nullptr, 0);
    m_context->PSSetShader(m_psSample.Get(), nullptr, 0);
    m_context->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
    m_context->PSSetShaderResources(0, 1, &srcSRV);

    m_context->Draw(4, 0);

    // Unbind SRV to be safe for next frame (if the same texture is written again)
    ID3D11ShaderResourceView* nullSrv[1] = { nullptr };
    m_context->PSSetShaderResources(0, 1, nullSrv);

    return m_swapchain->Present(vsync ? 1 : 0, 0);
}

void SwapChainPresenter::Shutdown()
{
    if (m_swapchain) { m_swapchain->SetFullscreenState(FALSE, nullptr); m_swapchain.Reset(); }
    if (m_hwnd) { DestroyWindow(m_hwnd); m_hwnd = nullptr; }

    m_rtv.Reset();
    m_vs.Reset();
    m_psSample.Reset();
    m_il.Reset();
    m_vb.Reset();
    m_sampler.Reset();
    m_rsNoCull.Reset();
    m_context.Reset();
    m_device.Reset();
}

LRESULT CALLBACK SwapChainPresenter::WndProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l)
{
    if (msg == WM_DESTROY) PostQuitMessage(0);
    return DefWindowProc(hwnd, msg, w, l);
}
