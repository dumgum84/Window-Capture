#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

/// Tiny helper that owns a Win32 window + DXGI swap chain,
/// draws a full-screen textured quad from an SRV,
/// and calls Present().
class SwapChainPresenter
{
public:
    HRESULT Initialize(ID3D11Device* device,
        ID3D11DeviceContext* context,
        UINT width, UINT height);

    /// Draws the provided SRV and presents it (flip discard).
    HRESULT Present(ID3D11ShaderResourceView* srcSRV, bool vsync);

    void Shutdown();

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l);

    HWND   m_hwnd = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Device>            m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>     m_context;
    Microsoft::WRL::ComPtr<IDXGISwapChain1>         m_swapchain;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView>  m_rtv;

    Microsoft::WRL::ComPtr<ID3D11VertexShader>      m_vs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>       m_psSample;
    Microsoft::WRL::ComPtr<ID3D11InputLayout>       m_il;
    Microsoft::WRL::ComPtr<ID3D11Buffer>            m_vb;
    Microsoft::WRL::ComPtr<ID3D11SamplerState>      m_sampler;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState>   m_rsNoCull;

    UINT m_width = 0;
    UINT m_height = 0;
};
