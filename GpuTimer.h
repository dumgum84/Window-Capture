#pragma once
#include <d3d11.h>
#include <wrl/client.h>

/// Simple RAII-ish GPU timestamp range timer.
/// Usage:
///   timer.Begin(ctx);
///   ... your GPU work ...
///   timer.End(ctx);
///   double ms = timer.GetElapsedMS();
class GpuTimer
{
public:
    HRESULT Initialize(ID3D11Device* device);

    void Begin(ID3D11DeviceContext* ctx);
    void End(ID3D11DeviceContext* ctx);

    double GetElapsedMS() const { return m_elapsedMS; }

private:
    Microsoft::WRL::ComPtr<ID3D11Query> m_qDisjoint, m_qStart, m_qEnd;
    double m_elapsedMS = 0.0;
};
