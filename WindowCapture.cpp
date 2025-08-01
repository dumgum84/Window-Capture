// app/RAISE2x.cpp  —  Step 1 (final, cleaned):
// DXGI Desktop Duplication (cropped to a chosen window) -> simple presenter window
// + GPU timestamp timers. No debug spam, no temporary file dumps.
//
// Key pitfalls handled and documented:
//  - DPI awareness (per‑monitor V2 when available).
//  - Cropping (window rect ∩ monitor rect), clamped to monitor space.
//  - SRV unbinding before writing to the same texture on the GPU.
//  - Excluding our preview window from being captured (so no recursive “hall of mirrors”).
//  - Robust timing using D3D11 timestamp queries.
//  - Top‑level SEH so crashes print an error to stdout instead of silently dying.

#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cstdio>
#include <chrono>
#include <atomic>
#include <algorithm>
#include <sstream>
#include <cstdint>

#include "SwapChainPresenter.h"
#include "GpuTimer.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;

// ---------------- DPI awareness ----------------
#ifndef DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
typedef HANDLE DPI_AWARENESS_CONTEXT;
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 ((DPI_AWARENESS_CONTEXT)-4)
#endif

static void MakeProcessDpiAware()
{
    HMODULE user32 = LoadLibraryW(L"user32.dll");
    if (user32)
    {
        using SetProcessDpiAwarenessContext_t = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
        auto pSetProcessDpiAwarenessContext =
            reinterpret_cast<SetProcessDpiAwarenessContext_t>(
                GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        if (pSetProcessDpiAwarenessContext)
        {
            if (pSetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
            {
                FreeLibrary(user32);
                return;
            }
        }
        FreeLibrary(user32);
    }
    // Fallback for older Windows
    SetProcessDPIAware();
}

// ---------------- helpers ----------------
static void PumpMessages()
{
    MSG msg{};
    while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
}

static RECT Intersect(const RECT& a, const RECT& b)
{
    RECT r;
    r.left = std::max(a.left, b.left);
    r.top = std::max(a.top, b.top);
    r.right = std::min(a.right, b.right);
    r.bottom = std::min(a.bottom, b.bottom);
    if (r.right < r.left)  r.right = r.left;
    if (r.bottom < r.top)   r.bottom = r.top;
    return r;
}

// Minimal helper: ask the user to alt‑tab to the window and hit F9.
static HWND SelectWindowInteractive()
{
    HWND console = GetConsoleWindow();
    printf("Alt-Tab to the window you want to capture, then press F9...\n");
    while (true)
    {
        PumpMessages();
        if (GetAsyncKeyState(VK_F9) & 1)
        {
            HWND fg = GetForegroundWindow();
            if (fg && fg != console)
            {
                printf("Selected HWND = 0x%p\n", fg);
                return fg;
            }
            printf("Still console; try again.\n");
        }
        Sleep(10);
    }
}

// Find the monitor/output that overlaps most with the chosen window (so we crop properly).
static HRESULT PickOutputForWindow(HWND hwnd,
    ComPtr<IDXGIAdapter>& outAdapter,
    ComPtr<IDXGIOutput>& outOutput,
    RECT& outOutputRect)
{
    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;

    RECT wr; GetWindowRect(hwnd, &wr);
    SIZE_T bestArea = 0;

    for (UINT ai = 0; ; ++ai)
    {
        ComPtr<IDXGIAdapter> adapter;
        if (factory->EnumAdapters(ai, &adapter) == DXGI_ERROR_NOT_FOUND)
            break;

        for (UINT oi = 0; ; ++oi)
        {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND)
                break;

            DXGI_OUTPUT_DESC desc{}; output->GetDesc(&desc);
            RECT orect = desc.DesktopCoordinates;
            RECT inter = Intersect(orect, wr);
            SIZE_T area = SIZE_T(inter.right - inter.left) * SIZE_T(inter.bottom - inter.top);
            if (area > bestArea)
            {
                bestArea = area;
                outAdapter = adapter;
                outOutput = output;
                outOutputRect = orect;
            }
        }
    }
    return (bestArea > 0) ? S_OK : E_FAIL;
}

// ---------------- capturer ----------------
class DesktopDuplicationCapturer
{
public:
    HRESULT Init(ID3D11Device* device, ID3D11DeviceContext* ctx, HWND target)
    {
        m_device = device; m_ctx = ctx;

        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIOutput>  output;
        RECT outRect{};
        HRESULT hr = PickOutputForWindow(target, adapter, output, outRect);
        if (FAILED(hr)) return hr;

        m_outputRect = outRect;

        RECT wr; GetWindowRect(target, &wr);
        RECT inter = Intersect(wr, outRect);

        LONG monW = outRect.right - outRect.left;
        LONG monH = outRect.bottom - outRect.top;

        // Convert to monitor-space, clamp
        m_crop.left = std::max<LONG>(0, inter.left - outRect.left);
        m_crop.top = std::max<LONG>(0, inter.top - outRect.top);
        m_crop.right = std::min<LONG>(monW, inter.right - outRect.left);
        m_crop.bottom = std::min<LONG>(monH, inter.bottom - outRect.top);

        m_cropSize.cx = m_crop.right - m_crop.left;
        m_cropSize.cy = m_crop.bottom - m_crop.top;

        printf("MonitorRect  : [%ld,%ld - %ld,%ld]  (%ld x %ld)\n",
            outRect.left, outRect.top, outRect.right, outRect.bottom,
            monW, monH);
        printf("WindowRect   : [%ld,%ld - %ld,%ld]\n",
            wr.left, wr.top, wr.right, wr.bottom);
        printf("CropBox(px)  : L=%ld T=%ld R=%ld B=%ld  (w=%ld h=%ld)\n",
            m_crop.left, m_crop.top, m_crop.right, m_crop.bottom,
            m_cropSize.cx, m_cropSize.cy);

        if (m_cropSize.cx <= 0 || m_cropSize.cy <= 0) return E_FAIL;

        ComPtr<IDXGIOutput1> output1;
        hr = output.As(&output1);
        if (FAILED(hr)) return hr;

        return output1->DuplicateOutput(device, &m_dup);
    }

    void Shutdown()
    {
        m_dup.Reset(); m_device.Reset(); m_ctx.Reset();
    }

    SIZE CroppedSize() const { return m_cropSize; }

    HRESULT CaptureNext(ID3D11Texture2D* outTex)
    {
        if (!m_dup) return E_FAIL;

        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource>   res;

        HRESULT hr = m_dup->AcquireNextFrame(16, &info, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return hr; // no new frame this tick
        if (FAILED(hr)) return hr;

        ComPtr<ID3D11Texture2D> desktopTex;
        res.As(&desktopTex);

        // **Important**:
        // If the texture we write into is also bound as an SRV somewhere, unbind it.
        // (We do that on the presenter side, but this is a good habit.)
        ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
        m_ctx->PSSetShaderResources(0, 1, nullSRV);

        // Crop copy
        D3D11_BOX box{};
        box.left = (UINT)m_crop.left;
        box.top = (UINT)m_crop.top;
        box.right = (UINT)m_crop.right;
        box.bottom = (UINT)m_crop.bottom;
        box.front = 0;
        box.back = 1;

        m_ctx->CopySubresourceRegion(outTex, 0, 0, 0, 0, desktopTex.Get(), 0, &box);

        m_dup->ReleaseFrame();
        return S_OK;
    }

private:
    ComPtr<ID3D11Device>           m_device;
    ComPtr<ID3D11DeviceContext>    m_ctx;
    ComPtr<IDXGIOutputDuplication> m_dup;
    RECT  m_outputRect{}, m_crop{};
    SIZE  m_cropSize{ 0,0 };
};

// ---------------- device helper ----------------
static HRESULT CreateD3D11Device(ComPtr<ID3D11Device>& device,
    ComPtr<ID3D11DeviceContext>& ctx)
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#if _DEBUG
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };
    D3D_FEATURE_LEVEL level{};
    return D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        flags, levels, _countof(levels),
        D3D11_SDK_VERSION,
        &device, &level, &ctx
    );
}

// ---------------- top-level SEH ----------------
static LONG CALLBACK TopLevelSEH(EXCEPTION_POINTERS* p)
{
    std::ostringstream oss;
    oss << "FATAL SEH: 0x" << std::hex << p->ExceptionRecord->ExceptionCode << "\n";
    OutputDebugStringA(oss.str().c_str());
    printf("%s", oss.str().c_str());
    return EXCEPTION_EXECUTE_HANDLER;
}

// ---------------- main ----------------
int main()
{
    MakeProcessDpiAware();
    SetUnhandledExceptionFilter(TopLevelSEH);

    HWND hwnd = SelectWindowInteractive();
    if (!hwnd) return 1;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr = CreateD3D11Device(device, ctx);
    if (FAILED(hr))
    {
        printf("D3D11CreateDevice failed: 0x%08X\n", (uint32_t)hr);
        return 1;
    }

    DesktopDuplicationCapturer capturer;
    hr = capturer.Init(device.Get(), ctx.Get(), hwnd);
    if (FAILED(hr))
    {
        printf("Duplication init failed: 0x%08X\n", (uint32_t)hr);
        return 1;
    }

    SIZE cs = capturer.CroppedSize();
    printf("Capturing region (cropped): %d x %d\n", cs.cx, cs.cy);

    // The working texture we capture into (and present from).
    ComPtr<ID3D11Texture2D> outputTex;
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = (UINT)cs.cx;
        desc.Height = (UINT)cs.cy;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        hr = device->CreateTexture2D(&desc, nullptr, &outputTex);
        if (FAILED(hr))
        {
            printf("CreateTexture2D failed: 0x%08X\n", (uint32_t)hr);
            return 1;
        }
    }

    ComPtr<ID3D11ShaderResourceView> outputSRV;
    hr = device->CreateShaderResourceView(outputTex.Get(), nullptr, &outputSRV);
    if (FAILED(hr))
    {
        printf("CreateShaderResourceView failed: 0x%08X\n", (uint32_t)hr);
        return 1;
    }

    // The preview window (excluded from duplication).
    SwapChainPresenter presenter;
    hr = presenter.Initialize(device.Get(), ctx.Get(), (UINT)cs.cx, (UINT)cs.cy);
    if (FAILED(hr))
    {
        printf("Presenter init failed: 0x%08X\n", (uint32_t)hr);
        MessageBoxA(nullptr, "Presenter init failed", "RAISE2x", MB_ICONERROR);
        return 1;
    }

    // GPU timers
    GpuTimer timerCapture, timerPresent;
    timerCapture.Initialize(device.Get());
    timerPresent.Initialize(device.Get());

    std::atomic<uint64_t> frameCounter{ 0 };
    auto lastTime = std::chrono::steady_clock::now();
    uint64_t lastCount = 0;

    printf("Capturing... (ESC to quit)\n");

    bool running = true;
    while (running)
    {
        PumpMessages();
        if (GetAsyncKeyState(VK_ESCAPE) & 1)
            running = false;

        // Capture
        timerCapture.Begin(ctx.Get());
        HRESULT hrCap = capturer.CaptureNext(outputTex.Get());
        timerCapture.End(ctx.Get());

        if (hrCap == DXGI_ERROR_WAIT_TIMEOUT)
        {
            // no new frame yet, just skip present
        }
        else if (FAILED(hrCap))
        {
            printf("CaptureNext failed: 0x%08X\n", (uint32_t)hrCap);
            break;
        }
        else
        {
            frameCounter++;

            // Present
            timerPresent.Begin(ctx.Get());
            HRESULT hrPres = presenter.Present(outputSRV.Get(), /*vsync=*/false);
            timerPresent.End(ctx.Get());
            if (FAILED(hrPres))
            {
                printf("Present failed: 0x%08X\n", (uint32_t)hrPres);
                break;
            }
        }

        // Once per second, print a short line
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - lastTime).count() >= 1)
        {
            uint64_t count = frameCounter.load();
            uint64_t fps = count - lastCount;
            lastCount = count;
            lastTime = now;

            printf("FPS: %llu | Capture: %.3f ms | Present: %.3f ms\n",
                (unsigned long long)fps,
                timerCapture.GetElapsedMS(),
                timerPresent.GetElapsedMS());
        }

        Sleep(1);
    }

    presenter.Shutdown();
    capturer.Shutdown();
    return 0;
}
