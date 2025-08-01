#include "GpuTimer.h"

using Microsoft::WRL::ComPtr;

HRESULT GpuTimer::Initialize(ID3D11Device* device)
{
    D3D11_QUERY_DESC desc = {};

    // Disjoint
    desc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    HRESULT hr = device->CreateQuery(&desc, &m_qDisjoint);
    if (FAILED(hr)) return hr;

    // Start / end timestamps
    desc.Query = D3D11_QUERY_TIMESTAMP;
    hr = device->CreateQuery(&desc, &m_qStart);
    if (FAILED(hr)) return hr;

    hr = device->CreateQuery(&desc, &m_qEnd);
    return hr;
}

void GpuTimer::Begin(ID3D11DeviceContext* ctx)
{
    ctx->Begin(m_qDisjoint.Get()); // start disjoint
    ctx->End(m_qStart.Get());      // write start timestamp
}

void GpuTimer::End(ID3D11DeviceContext* ctx)
{
    ctx->End(m_qEnd.Get());        // write end timestamp
    ctx->End(m_qDisjoint.Get());   // end disjoint

    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dis{};
    while (ctx->GetData(m_qDisjoint.Get(), &dis, sizeof(dis), 0) == S_FALSE) {}

    if (dis.Disjoint || dis.Frequency == 0)
    {
        m_elapsedMS = 0.0;
        return;
    }

    UINT64 t0 = 0, t1 = 0;
    while (ctx->GetData(m_qStart.Get(), &t0, sizeof(t0), 0) == S_FALSE) {}
    while (ctx->GetData(m_qEnd.Get(), &t1, sizeof(t1), 0) == S_FALSE) {}

    m_elapsedMS = double(t1 - t0) * 1000.0 / double(dis.Frequency);
}
