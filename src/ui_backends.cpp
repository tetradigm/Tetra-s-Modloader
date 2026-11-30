#include "ui_backends.h"

#include <d3d11.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <gl/GL.h>

#include <cstring>
#include <vector>

namespace tml::uikit {

namespace {

std::wstring GetSysDllPath(const wchar_t* dllName) {
    wchar_t sysDir[MAX_PATH] = {};
    UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return dllName;
    std::wstring p(sysDir, n);
    if (p.back() != L'\\') p.push_back(L'\\');
    p += dllName;
    return p;
}

template <typename T>
void SafeRelease(T*& ptr) {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

using PFN_D3DCompileFn = HRESULT(WINAPI*)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

PFN_D3DCompileFn LoadD3DCompileProc() {
    static PFN_D3DCompileFn s_fn = nullptr;
    if (s_fn) return s_fn;

    static const wchar_t* const kNames[] = {
        L"d3dcompiler_47.dll",
        L"d3dcompiler_46.dll",
        L"d3dcompiler_43.dll",
    };
    for (const wchar_t* name : kNames) {
        HMODULE mod = LoadLibraryW(GetSysDllPath(name).c_str());
        if (!mod) mod = LoadLibraryW(name);
        if (mod) {
            auto p = reinterpret_cast<PFN_D3DCompileFn>(
                reinterpret_cast<void*>(GetProcAddress(mod, "D3DCompile")));
            if (p) {
                s_fn = p;
                return s_fn;
            }
        }
    }
    return nullptr;
}

} // namespace

// ============================================================================
// DirectX 11 Clean-Room Backend
// ============================================================================
struct Dx11Backend::Impl {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11InputLayout* layout = nullptr;
    ID3D11Buffer* cbProj = nullptr;
    ID3D11Buffer* vb = nullptr;
    ID3D11Buffer* ib = nullptr;
    size_t vbCapacity = 0;
    size_t ibCapacity = 0;
    ID3D11ShaderResourceView* fontSrv = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11BlendState* blendState = nullptr;
    ID3D11RasterizerState* rastState = nullptr;
    ID3D11DepthStencilState* depthState = nullptr;
};

Dx11Backend::~Dx11Backend() {
    Shutdown();
}

bool Dx11Backend::IsInitialized() const {
    return impl_ != nullptr;
}

bool Dx11Backend::Init(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    Shutdown();
    if (!dev || !ctx) return false;

    PFN_D3DCompileFn fnCompile = LoadD3DCompileProc();
    if (!fnCompile) return false;

    static const char kVsSrc[] =
        "cbuffer CbProj : register(b0) { float4 uProj; };\n"
        "struct VsIn { float2 pos : POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
        "struct PsIn { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
        "PsIn main(VsIn i) {\n"
        "    PsIn o;\n"
        "    o.pos = float4(i.pos.x * uProj.x + uProj.z, i.pos.y * uProj.y + uProj.w, 0.0f, 1.0f);\n"
        "    o.uv = i.uv;\n"
        "    o.col = i.col;\n"
        "    return o;\n"
        "}\n";

    static const char kPsSrc[] =
        "Texture2D uTex : register(t0);\n"
        "SamplerState uSamp : register(s0);\n"
        "struct PsIn { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
        "float4 main(PsIn i) : SV_TARGET {\n"
        "    return i.col * uTex.Sample(uSamp, i.uv);\n"
        "}\n";

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    HRESULT hr = fnCompile(kVsSrc, sizeof(kVsSrc) - 1, nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsBlob, nullptr);
    if (FAILED(hr) || !vsBlob) {
        SafeRelease(vsBlob);
        return false;
    }
    hr = fnCompile(kPsSrc, sizeof(kPsSrc) - 1, nullptr, nullptr, nullptr, "main", "ps_4_0", 0, 0, &psBlob, nullptr);
    if (FAILED(hr) || !psBlob) {
        SafeRelease(vsBlob);
        SafeRelease(psBlob);
        return false;
    }

    auto* p = new Impl();
    p->dev = dev;
    p->ctx = ctx;
    p->dev->AddRef();
    p->ctx->AddRef();

    bool ok = true;
    if (FAILED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &p->vs))) ok = false;
    if (ok && FAILED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &p->ps))) ok = false;

    D3D11_INPUT_ELEMENT_DESC ied[3]{};
    ied[0] = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    ied[1] = {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0};
    ied[2] = {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0};
    if (ok && FAILED(dev->CreateInputLayout(ied, 3, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &p->layout))) ok = false;

    SafeRelease(vsBlob);
    SafeRelease(psBlob);

    if (ok) {
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = 16;
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&cbd, nullptr, &p->cbProj))) ok = false;
    }

    if (ok) {
        const FontAtlasData& atlas = GetFontAtlas();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(atlas.width);
        td.Height = static_cast<UINT>(atlas.height);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = atlas.rgbaPixels.data();
        init.SysMemPitch = static_cast<UINT>(atlas.width * 4);

        ID3D11Texture2D* tex = nullptr;
        if (FAILED(dev->CreateTexture2D(&td, &init, &tex)) || !tex) {
            ok = false;
        } else {
            D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
            srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvd.Texture2D.MipLevels = 1;
            if (FAILED(dev->CreateShaderResourceView(tex, &srvd, &p->fontSrv))) ok = false;
            tex->Release();
        }
    }

    if (ok) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
        if (FAILED(dev->CreateSamplerState(&sd, &p->sampler))) ok = false;
    }

    if (ok) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(dev->CreateBlendState(&bd, &p->blendState))) ok = false;
    }

    if (ok) {
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.ScissorEnable = TRUE;
        rd.DepthClipEnable = TRUE;
        if (FAILED(dev->CreateRasterizerState(&rd, &p->rastState))) ok = false;
    }

    if (ok) {
        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = FALSE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        if (FAILED(dev->CreateDepthStencilState(&dsd, &p->depthState))) ok = false;
    }

    impl_ = p;
    if (!ok) {
        Shutdown();
        return false;
    }
    return true;
}

void Dx11Backend::Shutdown() {
    if (!impl_) return;
    SafeRelease(impl_->depthState);
    SafeRelease(impl_->rastState);
    SafeRelease(impl_->blendState);
    SafeRelease(impl_->sampler);
    SafeRelease(impl_->fontSrv);
    SafeRelease(impl_->ib);
    SafeRelease(impl_->vb);
    SafeRelease(impl_->cbProj);
    SafeRelease(impl_->layout);
    SafeRelease(impl_->ps);
    SafeRelease(impl_->vs);
    SafeRelease(impl_->ctx);
    SafeRelease(impl_->dev);
    delete impl_;
    impl_ = nullptr;
}

void Dx11Backend::Render(const DrawData& dd) {
    if (!impl_ || dd.vertices.empty() || dd.indices.empty() || dd.displayW <= 0.0f || dd.displayH <= 0.0f) return;

    ID3D11Device* dev = impl_->dev;
    ID3D11DeviceContext* ctx = impl_->ctx;

    // Grow dynamic VB/IB if needed
    if (!impl_->vb || impl_->vbCapacity < dd.vertices.size()) {
        SafeRelease(impl_->vb);
        impl_->vbCapacity = dd.vertices.size() + 2048;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = static_cast<UINT>(impl_->vbCapacity * sizeof(Vertex));
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &impl_->vb))) return;
    }
    if (!impl_->ib || impl_->ibCapacity < dd.indices.size()) {
        SafeRelease(impl_->ib);
        impl_->ibCapacity = dd.indices.size() + 4096;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = static_cast<UINT>(impl_->ibCapacity * sizeof(uint32_t));
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &impl_->ib))) return;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(ctx->Map(impl_->vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, dd.vertices.data(), dd.vertices.size() * sizeof(Vertex));
        ctx->Unmap(impl_->vb, 0);
    }
    if (SUCCEEDED(ctx->Map(impl_->ib, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, dd.indices.data(), dd.indices.size() * sizeof(uint32_t));
        ctx->Unmap(impl_->ib, 0);
    }
    if (SUCCEEDED(ctx->Map(impl_->cbProj, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        float proj[4] = {2.0f / dd.displayW, -2.0f / dd.displayH, -1.0f, 1.0f};
        std::memcpy(mapped.pData, proj, sizeof(proj));
        ctx->Unmap(impl_->cbProj, 0);
    }

    // Save D3D11 pipeline state
    struct SavedState {
        UINT scissorCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        UINT vpCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        ID3D11RasterizerState* rs = nullptr;
        ID3D11BlendState* bs = nullptr;
        FLOAT blendFactor[4]{};
        UINT sampleMask = 0;
        ID3D11DepthStencilState* dss = nullptr;
        UINT stencilRef = 0;
        ID3D11ShaderResourceView* psSrv = nullptr;
        ID3D11SamplerState* psSamp = nullptr;
        ID3D11PixelShader* ps = nullptr;
        ID3D11VertexShader* vs = nullptr;
        ID3D11GeometryShader* gs = nullptr;
        ID3D11HullShader* hs = nullptr;
        ID3D11DomainShader* ds = nullptr;
        ID3D11ClassInstance* psInst[256]{};
        ID3D11ClassInstance* vsInst[256]{};
        ID3D11ClassInstance* gsInst[256]{};
        UINT psInstCount = 256, vsInstCount = 256, gsInstCount = 256;
        ID3D11Buffer* vsCb = nullptr;
        D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ID3D11Buffer* ib = nullptr;
        DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN;
        UINT ibOff = 0;
        ID3D11Buffer* vb = nullptr;
        UINT vbStride = 0;
        UINT vbOff = 0;
        ID3D11InputLayout* il = nullptr;
    } st;

    ctx->RSGetScissorRects(&st.scissorCount, st.scissors);
    ctx->RSGetViewports(&st.vpCount, st.viewports);
    ctx->RSGetState(&st.rs);
    ctx->OMGetBlendState(&st.bs, st.blendFactor, &st.sampleMask);
    ctx->OMGetDepthStencilState(&st.dss, &st.stencilRef);
    ctx->PSGetShaderResources(0, 1, &st.psSrv);
    ctx->PSGetSamplers(0, 1, &st.psSamp);
    ctx->PSGetShader(&st.ps, st.psInst, &st.psInstCount);
    ctx->VSGetShader(&st.vs, st.vsInst, &st.vsInstCount);
    ctx->VSGetConstantBuffers(0, 1, &st.vsCb);
    ctx->GSGetShader(&st.gs, st.gsInst, &st.gsInstCount);
    ctx->HSGetShader(&st.hs, nullptr, nullptr);
    ctx->DSGetShader(&st.ds, nullptr, nullptr);
    ctx->IAGetPrimitiveTopology(&st.topo);
    ctx->IAGetIndexBuffer(&st.ib, &st.ibFmt, &st.ibOff);
    ctx->IAGetVertexBuffers(0, 1, &st.vb, &st.vbStride, &st.vbOff);
    ctx->IAGetInputLayout(&st.il);

    // Setup UI pipeline
    D3D11_VIEWPORT vp{};
    vp.Width = dd.displayW;
    vp.Height = dd.displayH;
    vp.MaxDepth = 1.0f;
    ctx->RSSetViewports(1, &vp);

    UINT stride = sizeof(Vertex);
    UINT offset = 0;
    ctx->IASetInputLayout(impl_->layout);
    ctx->IASetVertexBuffers(0, 1, &impl_->vb, &stride, &offset);
    ctx->IASetIndexBuffer(impl_->ib, DXGI_FORMAT_R32_UINT, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ctx->VSSetShader(impl_->vs, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &impl_->cbProj);
    ctx->PSSetShader(impl_->ps, nullptr, 0);
    ctx->PSSetSamplers(0, 1, &impl_->sampler);
    ctx->PSSetShaderResources(0, 1, &impl_->fontSrv);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->HSSetShader(nullptr, nullptr, 0);
    ctx->DSSetShader(nullptr, nullptr, 0);

    const float bf[4] = {0, 0, 0, 0};
    ctx->OMSetBlendState(impl_->blendState, bf, 0xFFFFFFFFu);
    ctx->OMSetDepthStencilState(impl_->depthState, 0);
    ctx->RSSetState(impl_->rastState);

    for (const DrawCmd& cmd : dd.cmds) {
        if (cmd.indexCount == 0) continue;
        D3D11_RECT r{};
        r.left = static_cast<LONG>(std::max(0.0f, cmd.clipRect.x0));
        r.top = static_cast<LONG>(std::max(0.0f, cmd.clipRect.y0));
        r.right = static_cast<LONG>(std::min(dd.displayW, cmd.clipRect.x1));
        r.bottom = static_cast<LONG>(std::min(dd.displayH, cmd.clipRect.y1));
        if (r.right <= r.left || r.bottom <= r.top) continue;
        ctx->RSSetScissorRects(1, &r);
        ctx->DrawIndexed(cmd.indexCount, cmd.indexOffset, 0);
    }

    // Restore pipeline state
    ctx->RSSetScissorRects(st.scissorCount, st.scissors);
    ctx->RSSetViewports(st.vpCount, st.viewports);
    ctx->RSSetState(st.rs); SafeRelease(st.rs);
    ctx->OMSetBlendState(st.bs, st.blendFactor, st.sampleMask); SafeRelease(st.bs);
    ctx->OMSetDepthStencilState(st.dss, st.stencilRef); SafeRelease(st.dss);
    ctx->PSSetShaderResources(0, 1, &st.psSrv); SafeRelease(st.psSrv);
    ctx->PSSetSamplers(0, 1, &st.psSamp); SafeRelease(st.psSamp);
    ctx->PSSetShader(st.ps, st.psInst, st.psInstCount); SafeRelease(st.ps);
    for (UINT i = 0; i < st.psInstCount; ++i) SafeRelease(st.psInst[i]);
    ctx->VSSetShader(st.vs, st.vsInst, st.vsInstCount); SafeRelease(st.vs);
    for (UINT i = 0; i < st.vsInstCount; ++i) SafeRelease(st.vsInst[i]);
    ctx->VSSetConstantBuffers(0, 1, &st.vsCb); SafeRelease(st.vsCb);
    ctx->GSSetShader(st.gs, st.gsInst, st.gsInstCount); SafeRelease(st.gs);
    for (UINT i = 0; i < st.gsInstCount; ++i) SafeRelease(st.gsInst[i]);
    ctx->HSSetShader(st.hs, nullptr, 0); SafeRelease(st.hs);
    ctx->DSSetShader(st.ds, nullptr, 0); SafeRelease(st.ds);
    ctx->IASetPrimitiveTopology(st.topo);
    ctx->IASetIndexBuffer(st.ib, st.ibFmt, st.ibOff); SafeRelease(st.ib);
    ctx->IASetVertexBuffers(0, 1, &st.vb, &st.vbStride, &st.vbOff); SafeRelease(st.vb);
    ctx->IASetInputLayout(st.il); SafeRelease(st.il);
}

// ============================================================================
// DirectX 9 Clean-Room Backend (D3D9Ex Compatible)
// ============================================================================
struct Dx9Vert {
    float x, y, z;
    D3DCOLOR col;
    float u, v;
};
constexpr DWORD kDx9Fvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1;

struct Dx9Backend::Impl {
    IDirect3DDevice9* dev = nullptr;
    IDirect3DTexture9* fontTex = nullptr;
    IDirect3DVertexBuffer9* vb = nullptr;
    IDirect3DIndexBuffer9* ib = nullptr;
    size_t vbCapacity = 0;
    size_t ibCapacity = 0;
};

static bool CreateDx9FontTexture(IDirect3DDevice9* dev, IDirect3DTexture9*& outTex) {
    outTex = nullptr;
    if (!dev) return false;
    const FontAtlasData& atlas = GetFontAtlas();
    if (atlas.width <= 0 || atlas.height <= 0 || atlas.rgbaPixels.empty()) return false;

    IDirect3DTexture9* sysTex = nullptr;
    if (FAILED(dev->CreateTexture(static_cast<UINT>(atlas.width), static_cast<UINT>(atlas.height), 1, 0,
                                  D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sysTex, nullptr)) || !sysTex) {
        return false;
    }

    D3DLOCKED_RECT lr{};
    if (SUCCEEDED(sysTex->LockRect(0, &lr, nullptr, 0))) {
        for (int y = 0; y < atlas.height; ++y) {
            uint8_t* dstRow = static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch;
            const uint8_t* srcRow = atlas.rgbaPixels.data() + static_cast<size_t>(y) * atlas.width * 4;
            for (int x = 0; x < atlas.width; ++x) {
                // RGBA -> BGRA bytes for D3DFMT_A8R8G8B8
                dstRow[x * 4 + 0] = srcRow[x * 4 + 2];
                dstRow[x * 4 + 1] = srcRow[x * 4 + 1];
                dstRow[x * 4 + 2] = srcRow[x * 4 + 0];
                dstRow[x * 4 + 3] = srcRow[x * 4 + 3];
            }
        }
        sysTex->UnlockRect(0);
    }

    IDirect3DTexture9* gpuTex = nullptr;
    if (FAILED(dev->CreateTexture(static_cast<UINT>(atlas.width), static_cast<UINT>(atlas.height), 1, 0,
                                  D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &gpuTex, nullptr)) || !gpuTex) {
        sysTex->Release();
        return false;
    }

    HRESULT hr = dev->UpdateTexture(sysTex, gpuTex);
    sysTex->Release();
    if (FAILED(hr)) {
        gpuTex->Release();
        return false;
    }
    outTex = gpuTex;
    return true;
}

Dx9Backend::~Dx9Backend() {
    Shutdown();
}

bool Dx9Backend::IsInitialized() const {
    return impl_ != nullptr;
}

bool Dx9Backend::Init(IDirect3DDevice9* dev) {
    Shutdown();
    if (!dev) return false;
    auto* p = new Impl();
    p->dev = dev;
    p->dev->AddRef();
    if (!CreateDx9FontTexture(dev, p->fontTex)) {
        impl_ = p;
        Shutdown();
        return false;
    }
    impl_ = p;
    return true;
}

void Dx9Backend::Shutdown() {
    if (!impl_) return;
    OnLostDevice();
    SafeRelease(impl_->dev);
    delete impl_;
    impl_ = nullptr;
}

void Dx9Backend::OnLostDevice() {
    if (!impl_) return;
    SafeRelease(impl_->ib);
    SafeRelease(impl_->vb);
    SafeRelease(impl_->fontTex);
    impl_->vbCapacity = 0;
    impl_->ibCapacity = 0;
}

bool Dx9Backend::OnResetDevice() {
    if (!impl_ || !impl_->dev) return false;
    if (!impl_->fontTex) {
        return CreateDx9FontTexture(impl_->dev, impl_->fontTex);
    }
    return true;
}

void Dx9Backend::Render(const DrawData& dd) {
    if (!impl_ || !impl_->dev || dd.vertices.empty() || dd.indices.empty() || dd.displayW <= 0.0f || dd.displayH <= 0.0f) return;
    IDirect3DDevice9* dev = impl_->dev;
    if (!impl_->fontTex && !OnResetDevice()) return;

    if (!impl_->vb || impl_->vbCapacity < dd.vertices.size()) {
        SafeRelease(impl_->vb);
        impl_->vbCapacity = dd.vertices.size() + 2048;
        if (FAILED(dev->CreateVertexBuffer(static_cast<UINT>(impl_->vbCapacity * sizeof(Dx9Vert)),
                                           D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, kDx9Fvf,
                                           D3DPOOL_DEFAULT, &impl_->vb, nullptr))) {
            return;
        }
    }
    if (!impl_->ib || impl_->ibCapacity < dd.indices.size()) {
        SafeRelease(impl_->ib);
        impl_->ibCapacity = dd.indices.size() + 4096;
        if (FAILED(dev->CreateIndexBuffer(static_cast<UINT>(impl_->ibCapacity * sizeof(uint32_t)),
                                          D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFMT_INDEX32,
                                          D3DPOOL_DEFAULT, &impl_->ib, nullptr))) {
            return;
        }
    }

    void* vData = nullptr;
    if (SUCCEEDED(impl_->vb->Lock(0, static_cast<UINT>(dd.vertices.size() * sizeof(Dx9Vert)), &vData, D3DLOCK_DISCARD))) {
        auto* dst = static_cast<Dx9Vert*>(vData);
        for (size_t i = 0; i < dd.vertices.size(); ++i) {
            const Vertex& s = dd.vertices[i];
            uint32_t c = s.col;
            // PackRGBA: byte0=R, byte1=G, byte2=B, byte3=A -> D3DCOLOR_ARGB(a,r,g,b)
            uint32_t argb = (c & 0xFF00FF00u) | ((c & 0x000000FFu) << 16) | ((c & 0x00FF0000u) >> 16);
            dst[i] = {s.x, s.y, 0.0f, argb, s.u, s.v};
        }
        impl_->vb->Unlock();
    }

    void* iData = nullptr;
    if (SUCCEEDED(impl_->ib->Lock(0, static_cast<UINT>(dd.indices.size() * sizeof(uint32_t)), &iData, D3DLOCK_DISCARD))) {
        std::memcpy(iData, dd.indices.data(), dd.indices.size() * sizeof(uint32_t));
        impl_->ib->Unlock();
    }

    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb)) || !sb) return;
    sb->Capture();

    D3DMATRIX origWorld{}, origView{}, origProj{};
    dev->GetTransform(D3DTS_WORLD, &origWorld);
    dev->GetTransform(D3DTS_VIEW, &origView);
    dev->GetTransform(D3DTS_PROJECTION, &origProj);

    D3DVIEWPORT9 vp{};
    vp.Width = static_cast<DWORD>(dd.displayW);
    vp.Height = static_cast<DWORD>(dd.displayH);
    vp.MaxZ = 1.0f;
    dev->SetViewport(&vp);

    dev->SetPixelShader(nullptr);
    dev->SetVertexShader(nullptr);
    dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
    dev->SetRenderState(D3DRS_DESTBLENDALPHA, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_RANGEFOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_CLIPPING, TRUE);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);

    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);

    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);

    D3DMATRIX ident{};
    ident._11 = 1.0f;
    ident._22 = 1.0f;
    ident._33 = 1.0f;
    ident._44 = 1.0f;
    float L = 0.5f;
    float R = dd.displayW + 0.5f;
    float T = 0.5f;
    float B = dd.displayH + 0.5f;
    D3DMATRIX ortho{};
    ortho._11 = 2.0f / (R - L);
    ortho._22 = 2.0f / (T - B);
    ortho._33 = 0.5f;
    ortho._41 = (L + R) / (L - R);
    ortho._42 = (T + B) / (B - T);
    ortho._43 = 0.5f;
    ortho._44 = 1.0f;
    dev->SetTransform(D3DTS_WORLD, &ident);
    dev->SetTransform(D3DTS_VIEW, &ident);
    dev->SetTransform(D3DTS_PROJECTION, &ortho);

    dev->SetFVF(kDx9Fvf);
    dev->SetStreamSource(0, impl_->vb, 0, sizeof(Dx9Vert));
    dev->SetIndices(impl_->ib);
    dev->SetTexture(0, impl_->fontTex);

    for (const DrawCmd& cmd : dd.cmds) {
        if (cmd.indexCount == 0) continue;
        RECT r{};
        r.left = static_cast<LONG>(std::max(0.0f, cmd.clipRect.x0));
        r.top = static_cast<LONG>(std::max(0.0f, cmd.clipRect.y0));
        r.right = static_cast<LONG>(std::min(dd.displayW, cmd.clipRect.x1));
        r.bottom = static_cast<LONG>(std::min(dd.displayH, cmd.clipRect.y1));
        if (r.right <= r.left || r.bottom <= r.top) continue;
        dev->SetScissorRect(&r);
        dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, static_cast<UINT>(dd.vertices.size()),
                                  cmd.indexOffset, cmd.indexCount / 3);
    }

    dev->SetTransform(D3DTS_WORLD, &origWorld);
    dev->SetTransform(D3DTS_VIEW, &origView);
    dev->SetTransform(D3DTS_PROJECTION, &origProj);
    sb->Apply();
    sb->Release();
}

// ============================================================================
// OpenGL Clean-Room Backend (Zero Static opengl32.lib Import)
// ============================================================================
struct GlApi {
    HMODULE hGl = nullptr;
    void(APIENTRY* glGenTextures)(GLsizei, GLuint*) = nullptr;
    void(APIENTRY* glDeleteTextures)(GLsizei, const GLuint*) = nullptr;
    void(APIENTRY* glBindTexture)(GLenum, GLuint) = nullptr;
    void(APIENTRY* glTexParameteri)(GLenum, GLenum, GLint) = nullptr;
    void(APIENTRY* glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid*) = nullptr;
    void(APIENTRY* glPixelStorei)(GLenum, GLint) = nullptr;
    void(APIENTRY* glGetIntegerv)(GLenum, GLint*) = nullptr;
    void(APIENTRY* glPushAttrib)(GLbitfield) = nullptr;
    void(APIENTRY* glPopAttrib)() = nullptr;
    void(APIENTRY* glEnable)(GLenum) = nullptr;
    void(APIENTRY* glDisable)(GLenum) = nullptr;
    void(APIENTRY* glBlendFunc)(GLenum, GLenum) = nullptr;
    void(APIENTRY* glViewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
    void(APIENTRY* glScissor)(GLint, GLint, GLsizei, GLsizei) = nullptr;
    void(APIENTRY* glMatrixMode)(GLenum) = nullptr;
    void(APIENTRY* glPushMatrix)() = nullptr;
    void(APIENTRY* glPopMatrix)() = nullptr;
    void(APIENTRY* glLoadIdentity)() = nullptr;
    void(APIENTRY* glOrtho)(GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble) = nullptr;
    void(APIENTRY* glEnableClientState)(GLenum) = nullptr;
    void(APIENTRY* glDisableClientState)(GLenum) = nullptr;
    void(APIENTRY* glVertexPointer)(GLint, GLenum, GLsizei, const GLvoid*) = nullptr;
    void(APIENTRY* glTexCoordPointer)(GLint, GLenum, GLsizei, const GLvoid*) = nullptr;
    void(APIENTRY* glColorPointer)(GLint, GLenum, GLsizei, const GLvoid*) = nullptr;
    void(APIENTRY* glDrawElements)(GLenum, GLsizei, GLenum, const GLvoid*) = nullptr;
    void(APIENTRY* glTexEnvi)(GLenum, GLenum, GLint) = nullptr;
    PROC(WINAPI* wglGetProcAddressFn)(LPCSTR) = nullptr;

    // Optional GL 2+/3+ unbinders
    void(APIENTRY* glUseProgram)(GLuint) = nullptr;
    void(APIENTRY* glBindBuffer)(GLenum, GLuint) = nullptr;
    void(APIENTRY* glBindVertexArray)(GLuint) = nullptr;
    void(APIENTRY* glActiveTexture)(GLenum) = nullptr;
    void(APIENTRY* glBindSampler)(GLuint, GLuint) = nullptr;
};

struct GlBackend::Impl {
    GlApi api;
    GLuint fontTex = 0;
};

template <typename Fn>
static bool ResolveGlProc(HMODULE hGl, const char* name, Fn& out) {
    out = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(hGl, name)));
    return out != nullptr;
}

template <typename Fn>
static void ResolveGlExt(GlApi& api, const char* name, Fn& out) {
    void* p = reinterpret_cast<void*>(GetProcAddress(api.hGl, name));
    if (!p && api.wglGetProcAddressFn) {
        p = reinterpret_cast<void*>(api.wglGetProcAddressFn(name));
    }
    out = reinterpret_cast<Fn>(p);
}

GlBackend::~GlBackend() {
    Shutdown();
}

bool GlBackend::IsInitialized() const {
    return impl_ != nullptr;
}

bool GlBackend::Init() {
    Shutdown();
    HMODULE hGl = GetModuleHandleW(L"opengl32.dll");
    if (!hGl) return false;

    auto* p = new Impl();
    GlApi& g = p->api;
    g.hGl = hGl;

    bool ok = ResolveGlProc(hGl, "glGenTextures", g.glGenTextures) &&
              ResolveGlProc(hGl, "glDeleteTextures", g.glDeleteTextures) &&
              ResolveGlProc(hGl, "glBindTexture", g.glBindTexture) &&
              ResolveGlProc(hGl, "glTexParameteri", g.glTexParameteri) &&
              ResolveGlProc(hGl, "glTexImage2D", g.glTexImage2D) &&
              ResolveGlProc(hGl, "glPixelStorei", g.glPixelStorei) &&
              ResolveGlProc(hGl, "glGetIntegerv", g.glGetIntegerv) &&
              ResolveGlProc(hGl, "glPushAttrib", g.glPushAttrib) &&
              ResolveGlProc(hGl, "glPopAttrib", g.glPopAttrib) &&
              ResolveGlProc(hGl, "glEnable", g.glEnable) &&
              ResolveGlProc(hGl, "glDisable", g.glDisable) &&
              ResolveGlProc(hGl, "glBlendFunc", g.glBlendFunc) &&
              ResolveGlProc(hGl, "glViewport", g.glViewport) &&
              ResolveGlProc(hGl, "glScissor", g.glScissor) &&
              ResolveGlProc(hGl, "glMatrixMode", g.glMatrixMode) &&
              ResolveGlProc(hGl, "glPushMatrix", g.glPushMatrix) &&
              ResolveGlProc(hGl, "glPopMatrix", g.glPopMatrix) &&
              ResolveGlProc(hGl, "glLoadIdentity", g.glLoadIdentity) &&
              ResolveGlProc(hGl, "glOrtho", g.glOrtho) &&
              ResolveGlProc(hGl, "glEnableClientState", g.glEnableClientState) &&
              ResolveGlProc(hGl, "glDisableClientState", g.glDisableClientState) &&
              ResolveGlProc(hGl, "glVertexPointer", g.glVertexPointer) &&
              ResolveGlProc(hGl, "glTexCoordPointer", g.glTexCoordPointer) &&
              ResolveGlProc(hGl, "glColorPointer", g.glColorPointer) &&
              ResolveGlProc(hGl, "glDrawElements", g.glDrawElements) &&
              ResolveGlProc(hGl, "glTexEnvi", g.glTexEnvi);
    ResolveGlProc(hGl, "wglGetProcAddress", g.wglGetProcAddressFn);

    if (!ok) {
        delete p;
        return false;
    }

    ResolveGlExt(g, "glUseProgram", g.glUseProgram);
    ResolveGlExt(g, "glBindBuffer", g.glBindBuffer);
    ResolveGlExt(g, "glBindVertexArray", g.glBindVertexArray);
    ResolveGlExt(g, "glActiveTexture", g.glActiveTexture);
    ResolveGlExt(g, "glBindSampler", g.glBindSampler);

    const FontAtlasData& atlas = GetFontAtlas();
    GLint prevTex = 0;
    GLint prevUnpack = 4;
    g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    g.glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevUnpack);
    g.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    g.glGenTextures(1, &p->fontTex);
    g.glBindTexture(GL_TEXTURE_2D, p->fontTex);
    g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    g.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, atlas.width, atlas.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, atlas.rgbaPixels.data());

    g.glPixelStorei(GL_UNPACK_ALIGNMENT, prevUnpack);
    g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

    impl_ = p;
    return true;
}

void GlBackend::Shutdown() {
    if (!impl_) return;
    if (impl_->fontTex && impl_->api.glDeleteTextures) {
        impl_->api.glDeleteTextures(1, &impl_->fontTex);
        impl_->fontTex = 0;
    }
    delete impl_;
    impl_ = nullptr;
}

void GlBackend::Render(const DrawData& dd) {
    if (!impl_ || dd.vertices.empty() || dd.indices.empty() || dd.displayW <= 0.0f || dd.displayH <= 0.0f) return;
    GlApi& g = impl_->api;

    GLint prevProg = 0, prevVao = 0, prevVbo = 0, prevEbo = 0, prevActiveTex = 0, prevSampler = 0;
    if (g.glUseProgram) g.glGetIntegerv(0x8B8Du /*GL_CURRENT_PROGRAM*/, &prevProg);
    if (g.glBindVertexArray) g.glGetIntegerv(0x85B5u /*GL_VERTEX_ARRAY_BINDING*/, &prevVao);
    if (g.glBindBuffer) {
        g.glGetIntegerv(0x8894u /*GL_ARRAY_BUFFER_BINDING*/, &prevVbo);
        g.glGetIntegerv(0x8895u /*GL_ELEMENT_ARRAY_BUFFER_BINDING*/, &prevEbo);
    }
    if (g.glActiveTexture) g.glGetIntegerv(0x84E0u /*GL_ACTIVE_TEXTURE*/, &prevActiveTex);
    if (g.glBindSampler) g.glGetIntegerv(0x8919u /*GL_SAMPLER_BINDING*/, &prevSampler);

    g.glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_TRANSFORM_BIT | GL_VIEWPORT_BIT | GL_SCISSOR_BIT | GL_TEXTURE_BIT);

    if (g.glUseProgram) g.glUseProgram(0);
    if (g.glBindVertexArray) g.glBindVertexArray(0);
    if (g.glBindBuffer) {
        g.glBindBuffer(0x8892u /*GL_ARRAY_BUFFER*/, 0);
        g.glBindBuffer(0x8893u /*GL_ELEMENT_ARRAY_BUFFER*/, 0);
    }
    if (g.glActiveTexture) g.glActiveTexture(0x84C0u /*GL_TEXTURE0*/);
    if (g.glBindSampler) g.glBindSampler(0, 0);

    g.glEnable(GL_BLEND);
    g.glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    g.glDisable(GL_CULL_FACE);
    g.glDisable(GL_DEPTH_TEST);
    g.glDisable(GL_STENCIL_TEST);
    g.glDisable(GL_LIGHTING);
    g.glDisable(GL_FOG);
    g.glEnable(GL_SCISSOR_TEST);
    g.glEnable(GL_TEXTURE_2D);
    g.glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    g.glBindTexture(GL_TEXTURE_2D, impl_->fontTex);

    g.glViewport(0, 0, static_cast<GLsizei>(dd.displayW), static_cast<GLsizei>(dd.displayH));
    g.glMatrixMode(GL_PROJECTION);
    g.glPushMatrix();
    g.glLoadIdentity();
    g.glOrtho(0.0, static_cast<double>(dd.displayW), static_cast<double>(dd.displayH), 0.0, -1.0, 1.0);
    g.glMatrixMode(GL_MODELVIEW);
    g.glPushMatrix();
    g.glLoadIdentity();

    g.glEnableClientState(GL_VERTEX_ARRAY);
    g.glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    g.glEnableClientState(GL_COLOR_ARRAY);

    const auto* base = reinterpret_cast<const uint8_t*>(dd.vertices.data());
    g.glVertexPointer(2, GL_FLOAT, sizeof(Vertex), base + offsetof(Vertex, x));
    g.glTexCoordPointer(2, GL_FLOAT, sizeof(Vertex), base + offsetof(Vertex, u));
    g.glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(Vertex), base + offsetof(Vertex, col));

    for (const DrawCmd& cmd : dd.cmds) {
        if (cmd.indexCount == 0) continue;
        float x0 = std::max(0.0f, cmd.clipRect.x0);
        float y0 = std::max(0.0f, cmd.clipRect.y0);
        float x1 = std::min(dd.displayW, cmd.clipRect.x1);
        float y1 = std::min(dd.displayH, cmd.clipRect.y1);
        if (x1 <= x0 || y1 <= y0) continue;
        GLint sx = static_cast<GLint>(x0);
        GLint sy = static_cast<GLint>(dd.displayH - y1);
        GLsizei sw = static_cast<GLsizei>(x1 - x0);
        GLsizei sh = static_cast<GLsizei>(y1 - y0);
        g.glScissor(sx, sy, sw, sh);
        g.glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(cmd.indexCount), GL_UNSIGNED_INT,
                         dd.indices.data() + cmd.indexOffset);
    }

    g.glDisableClientState(GL_COLOR_ARRAY);
    g.glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    g.glDisableClientState(GL_VERTEX_ARRAY);

    g.glMatrixMode(GL_MODELVIEW);
    g.glPopMatrix();
    g.glMatrixMode(GL_PROJECTION);
    g.glPopMatrix();

    g.glPopAttrib();
    if (g.glActiveTexture && prevActiveTex != 0) g.glActiveTexture(static_cast<GLenum>(prevActiveTex));
    if (g.glBindSampler) g.glBindSampler(0, static_cast<GLuint>(prevSampler));
    if (g.glBindVertexArray) g.glBindVertexArray(static_cast<GLuint>(prevVao));
    if (g.glBindBuffer) {
        g.glBindBuffer(0x8892u, static_cast<GLuint>(prevVbo));
        g.glBindBuffer(0x8893u, static_cast<GLuint>(prevEbo));
    }
    if (g.glUseProgram) g.glUseProgram(static_cast<GLuint>(prevProg));
}

} // namespace tml::uikit
