#include <cstring>
#include <iterator>

#include <spdlog/spdlog.h>

#include <d3dcompiler.h>
#pragma comment(lib, "d3dcompiler") // D3DCOMPILER_47.dll is already delay-loaded project-wide

#include "Flat3DKatanga.hpp"

namespace vrmod {
namespace {
constexpr wchar_t KATANGA_MMF_NAME[] = L"Local\\KatangaMappedFile";
constexpr wchar_t KATANGA_MUTEX_NAME[] = L"KatangaSetupMutex";
constexpr wchar_t KATANGA_FRAME_READY_NAME[] = L"Local\\KatangaFrameReady";

DXGI_FORMAT view_format_for(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return fmt;
    }
}

// Katanga texture format for a source view format: keep 10-bit (HDR10) and FP16 (scRGB),
// everything else goes to BGRA8, which every Katanga consumer accepts.
DXGI_FORMAT out_format_for(DXGI_FORMAT view_fmt) {
    switch (view_fmt) {
    case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

const char* format_name(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "RGB10A2 (HDR10)";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "RGBA16F (scRGB)";
    default: return "BGRA8";
    }
}

// Fullscreen triangle; copies the shared SbS image into the Katanga texture and forces
// alpha to 1 (consumers expect an opaque image; the source may be 10-bit / BGRX).
const char g_katanga_hlsl[] = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

Texture2D    src  : register(t0);
SamplerState samp : register(s0);

float4 ps_main(VSOut i) : SV_Target {
    return float4(src.Sample(samp, i.uv).rgb, 1.0);
}
)";

// CPU wait (bounded) until the shared fence reached value - used before releasing or
// recreating resources the other device may still be touching.
void wait_fence(ID3D12Fence* fence, uint64_t value, DWORD timeout_ms) {
    if (fence == nullptr || value == 0 || fence->GetCompletedValue() >= value) {
        return;
    }

    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    if (ev == nullptr) {
        return;
    }

    if (SUCCEEDED(fence->SetEventOnCompletion(value, ev))) {
        WaitForSingleObject(ev, timeout_ms);
    }

    CloseHandle(ev);
}
} // namespace

Flat3DKatanga& Flat3DKatanga::get() {
    static Flat3DKatanga instance{};
    return instance;
}

bool Flat3DKatanga::setup_ipc() {
    if (m_ipc_ready) {
        return true;
    }

    if (m_ipc_failed) {
        return false;
    }

    // 8 bytes, not 4: VRScreenCap maps a 64-bit slot. Katanga.exe reads the low 32 bits.
    HANDLE mmf = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(uint64_t), KATANGA_MMF_NAME);

    if (mmf == nullptr) {
        spdlog::error("[Flat3D][Katanga] CreateFileMappingW failed (0x{:x})", GetLastError());
        m_ipc_failed = true;
        return false;
    }

    void* view = MapViewOfFile(mmf, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(uint64_t));

    if (view == nullptr) {
        spdlog::error("[Flat3D][Katanga] MapViewOfFile failed (0x{:x})", GetLastError());
        CloseHandle(mmf);
        m_ipc_failed = true;
        return false;
    }

    *(volatile uint64_t*)view = 0;

    HANDLE mutex = CreateMutexW(nullptr, FALSE, KATANGA_MUTEX_NAME);

    if (mutex == nullptr) {
        spdlog::error("[Flat3D][Katanga] CreateMutexW failed (0x{:x})", GetLastError());
        UnmapViewOfFile(view);
        CloseHandle(mmf);
        m_ipc_failed = true;
        return false;
    }

    // Optional: consumers that don't know it simply poll.
    m_frame_event = CreateEventW(nullptr, FALSE, FALSE, KATANGA_FRAME_READY_NAME);

    m_mmf = mmf;
    m_mmf_view = view;
    m_setup_mutex = mutex;
    m_ipc_ready = true;

    spdlog::info("[Flat3D][Katanga] IPC ready (Local\\KatangaMappedFile + KatangaSetupMutex{})",
        m_frame_event != nullptr ? " + Local\\KatangaFrameReady" : "");
    return true;
}

bool Flat3DKatanga::ensure_d3d11(ID3D12Device* device) {
    if (m_dev11 != nullptr && m_ctx11 != nullptr && m_fence11 != nullptr && m_fence12 != nullptr) {
        return true;
    }

    if (m_d3d11_failed) {
        return false;
    }

    const auto fail = [this](const char* what, HRESULT hr) {
        spdlog::error("[Flat3D][Katanga] output unavailable: {} (hr=0x{:08x})", what, (uint32_t)hr);
        m_d3d11_failed = true;
        return false;
    };

    // Same physical adapter as the game's D3D12 device - cross-adapter sharing isn't possible.
    using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    auto dxgi_module = LoadLibraryW(L"dxgi.dll");
    auto create_factory = dxgi_module != nullptr ? (CreateDXGIFactory1Fn)GetProcAddress(dxgi_module, "CreateDXGIFactory1") : nullptr;

    if (create_factory == nullptr) {
        return fail("dxgi.dll / CreateDXGIFactory1", E_FAIL);
    }

    ComPtr<IDXGIFactory4> factory{};
    HRESULT hr = create_factory(IID_PPV_ARGS(&factory));

    if (FAILED(hr)) {
        return fail("CreateDXGIFactory1", hr);
    }

    ComPtr<IDXGIAdapter1> adapter{};
    hr = factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter));

    if (FAILED(hr)) {
        return fail("EnumAdapterByLuid", hr);
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ComPtr<ID3D11Device> dev{};
    ComPtr<ID3D11DeviceContext> ctx{};
    hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels, (UINT)std::size(levels), D3D11_SDK_VERSION, &dev, nullptr, &ctx);

    if (FAILED(hr)) {
        return fail("D3D11CreateDevice", hr);
    }

    if (FAILED(hr = dev.As(&m_dev11)) || FAILED(hr = ctx.As(&m_ctx11))) {
        m_dev11.Reset();
        m_ctx11.Reset();
        return fail("ID3D11Device5 / ID3D11DeviceContext4", hr);
    }

    // Shared fence: created on the D3D12 side, opened on the D3D11 side.
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&m_fence12));

    if (FAILED(hr)) {
        return fail("D3D12 shared fence", hr);
    }

    hr = device->CreateSharedHandle(m_fence12.Get(), nullptr, GENERIC_ALL, nullptr, &m_fence_handle);

    if (FAILED(hr)) {
        return fail("D3D12 shared fence handle", hr);
    }

    hr = m_dev11->OpenSharedFence(m_fence_handle, IID_PPV_ARGS(&m_fence11));

    if (FAILED(hr)) {
        return fail("D3D11 shared fence", hr);
    }

    m_fence_value = 0;
    m_pending_read = false;

    if (!ensure_pipeline()) {
        m_d3d11_failed = true;
        return false;
    }

    spdlog::info("[Flat3D][Katanga] D3D11 bridge ready (same adapter as the game)");
    return true;
}

bool Flat3DKatanga::ensure_pipeline() {
    if (m_vs != nullptr && m_ps != nullptr && m_sampler != nullptr && m_rasterizer != nullptr) {
        return true;
    }

    const auto compile = [](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> errors{};
        const auto hr = D3DCompile(g_katanga_hlsl, strlen(g_katanga_hlsl), "flat3d_katanga", nullptr, nullptr, entry, target,
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &errors);

        if (FAILED(hr)) {
            spdlog::error("[Flat3D][Katanga] shader compile failed ({}): {}", entry,
                errors != nullptr ? (const char*)errors->GetBufferPointer() : "unknown error");
            return false;
        }

        return true;
    };

    ComPtr<ID3DBlob> vs_blob{};
    ComPtr<ID3DBlob> ps_blob{};

    if (!compile("vs_main", "vs_5_0", vs_blob) || !compile("ps_main", "ps_5_0", ps_blob)) {
        return false;
    }

    if (FAILED(m_dev11->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &m_vs)) ||
        FAILED(m_dev11->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &m_ps))) {
        spdlog::error("[Flat3D][Katanga] failed to create shaders");
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; // 1:1 copy, no filtering
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;

    if (FAILED(m_dev11->CreateSamplerState(&sd, &m_sampler))) {
        spdlog::error("[Flat3D][Katanga] failed to create sampler");
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;

    if (FAILED(m_dev11->CreateRasterizerState(&rd, &m_rasterizer))) {
        spdlog::error("[Flat3D][Katanga] failed to create rasterizer state");
        return false;
    }

    return true;
}

void Flat3DKatanga::release_shared() {
    m_out_rtv.Reset();
    m_out11.Reset();
    m_out_handle = nullptr; // KMT handle: not closable, dies with the texture
    m_src_srv.Reset();
    m_src11.Reset();
    m_tex12.Reset();
    m_rtv_heap.Reset();

    if (m_tex_handle != nullptr) {
        CloseHandle(m_tex_handle);
        m_tex_handle = nullptr;
    }

    if (m_mmf_view != nullptr) {
        *(volatile uint64_t*)m_mmf_view = 0;
    }

    m_width = m_height = 0;
    m_format = DXGI_FORMAT_UNKNOWN;
}

bool Flat3DKatanga::recreate(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format) {
    // Nothing may still be reading or writing the old textures.
    wait_fence(m_fence12.Get(), m_fence_value, 1000);

    // Gate (re)creation so a consumer can't open a half-made texture.
    const auto wait = WaitForSingleObject(m_setup_mutex, 1000);

    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
        spdlog::warn("[Flat3D][Katanga] setup mutex wait 0x{:x} - retrying next frame", (uint32_t)wait);
        return false;
    }

    release_shared();

    const auto done = [this](bool ok) {
        if (!ok) {
            release_shared();
        }

        ReleaseMutex(m_setup_mutex);
        return ok;
    };

    // 1. D3D12 shared render target the compose writes (game's backbuffer format = the PSO's).
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(&m_tex12));

    if (FAILED(hr)) {
        spdlog::error("[Flat3D][Katanga] shared D3D12 texture {}x{} fmt={} failed (hr=0x{:08x})", width, height, (int)format, (uint32_t)hr);
        return done(false);
    }

    m_tex12->SetName(L"Flat3D Katanga SbS");

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;

    if (FAILED(hr = device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_rtv_heap)))) {
        spdlog::error("[Flat3D][Katanga] RTV heap failed (hr=0x{:08x})", (uint32_t)hr);
        return done(false);
    }

    device->CreateRenderTargetView(m_tex12.Get(), nullptr, m_rtv_heap->GetCPUDescriptorHandleForHeapStart());

    if (FAILED(hr = device->CreateSharedHandle(m_tex12.Get(), nullptr, GENERIC_ALL, nullptr, &m_tex_handle))) {
        spdlog::error("[Flat3D][Katanga] CreateSharedHandle(texture) failed (hr=0x{:08x})", (uint32_t)hr);
        return done(false);
    }

    // 2. Open it on the D3D11 side.
    if (FAILED(hr = m_dev11->OpenSharedResource1(m_tex_handle, IID_PPV_ARGS(&m_src11)))) {
        spdlog::error("[Flat3D][Katanga] OpenSharedResource1 failed (hr=0x{:08x})", (uint32_t)hr);
        return done(false);
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = view_format_for(format);
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;

    if (FAILED(hr = m_dev11->CreateShaderResourceView(m_src11.Get(), &srv, &m_src_srv))) {
        spdlog::error("[Flat3D][Katanga] source SRV failed (hr=0x{:08x})", (uint32_t)hr);
        return done(false);
    }

    // 3. The texture consumers actually open, with a legacy KMT shared handle. It keeps the game's
    // HDR encoding: R10G10B10A2 for an HDR10 (PQ) backbuffer, FP16 for scRGB, BGRA8 otherwise.
    // Vision Restoration reads 10-bit as HDR10 and FP16 as linear HDR; 8-bit stays SDR.
    const auto out_format = out_format_for(view_format_for(format));
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = out_format;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    if (FAILED(hr = m_dev11->CreateTexture2D(&td, nullptr, &m_out11)) ||
        FAILED(hr = m_dev11->CreateRenderTargetView(m_out11.Get(), nullptr, &m_out_rtv))) {
        spdlog::error("[Flat3D][Katanga] Katanga texture {}x{} failed (hr=0x{:08x})", width, height, (uint32_t)hr);
        return done(false);
    }

    ComPtr<IDXGIResource> dxgi_res{};

    if (FAILED(hr = m_out11.As(&dxgi_res)) || FAILED(hr = dxgi_res->GetSharedHandle(&m_out_handle)) || m_out_handle == nullptr) {
        spdlog::error("[Flat3D][Katanga] GetSharedHandle failed (hr=0x{:08x})", (uint32_t)hr);
        return done(false);
    }

    // Clear once so a consumer that opens it before the first frame sees black, not garbage.
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    m_ctx11->ClearRenderTargetView(m_out_rtv.Get(), black);
    m_ctx11->Flush();

    // Low 32 bits = KMT handle, high = 0.
    *(volatile uint64_t*)m_mmf_view = (uint64_t)(uintptr_t)m_out_handle;

    m_width = width;
    m_height = height;
    m_format = format;

    spdlog::info("[Flat3D][Katanga] shared texture published {}x{} (eye {}x{}) {} handle=0x{:x}",
        width, height, width / 2, height, format_name(out_format), (uint32_t)(uintptr_t)m_out_handle);

    return done(true);
}

bool Flat3DKatanga::begin_frame(ID3D12Device* device, ID3D12CommandQueue* queue, uint32_t width, uint32_t height, DXGI_FORMAT format) {
    if (device == nullptr || queue == nullptr || width == 0 || height == 0 || format == DXGI_FORMAT_UNKNOWN) {
        return false;
    }

    if (!setup_ipc() || !ensure_d3d11(device)) {
        return false;
    }

    // The previous frame's D3D11 read must finish before this frame's compose overwrites the
    // shared texture (GPU-side wait, the CPU doesn't block).
    if (m_pending_read) {
        queue->Wait(m_fence12.Get(), m_fence_value);
        m_pending_read = false;
    }

    if (m_tex12 == nullptr || width != m_width || height != m_height || format != m_format) {
        if (!recreate(device, width, height, format)) {
            return false;
        }
    }

    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE Flat3DKatanga::rtv() const {
    return m_rtv_heap != nullptr ? m_rtv_heap->GetCPUDescriptorHandleForHeapStart() : D3D12_CPU_DESCRIPTOR_HANDLE{};
}

void Flat3DKatanga::publish(ID3D12CommandQueue* queue) {
    if (queue == nullptr || m_ctx11 == nullptr || m_src_srv == nullptr || m_out_rtv == nullptr) {
        return;
    }

    // Game queue: compose done -> v1. D3D11: wait v1, convert, signal v2.
    const auto compose_done = ++m_fence_value;
    queue->Signal(m_fence12.Get(), compose_done);
    m_ctx11->Wait(m_fence11.Get(), compose_done);

    m_ctx11->OMSetRenderTargets(1, m_out_rtv.GetAddressOf(), nullptr);
    m_ctx11->RSSetState(m_rasterizer.Get());
    m_ctx11->IASetInputLayout(nullptr);
    m_ctx11->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_ctx11->VSSetShader(m_vs.Get(), nullptr, 0);
    m_ctx11->PSSetShader(m_ps.Get(), nullptr, 0);
    m_ctx11->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
    m_ctx11->PSSetShaderResources(0, 1, m_src_srv.GetAddressOf());

    D3D11_VIEWPORT vp{};
    vp.Width = (float)m_width;
    vp.Height = (float)m_height;
    vp.MaxDepth = 1.0f;
    m_ctx11->RSSetViewports(1, &vp);
    m_ctx11->Draw(3, 0);

    ID3D11ShaderResourceView* null_srv = nullptr;
    m_ctx11->PSSetShaderResources(0, 1, &null_srv);
    ID3D11RenderTargetView* null_rtv = nullptr;
    m_ctx11->OMSetRenderTargets(1, &null_rtv, nullptr);

    const auto read_done = ++m_fence_value;
    m_ctx11->Signal(m_fence11.Get(), read_done);
    m_ctx11->Flush(); // no swapchain here to flush the queue for us
    m_pending_read = true;

    if (m_frame_event != nullptr) {
        SetEvent(m_frame_event);
    }

    if ((++m_published % 600) == 1) {
        spdlog::info("[Flat3D][Katanga] frames published: {}", m_published);
    }
}

void Flat3DKatanga::reset() {
    wait_fence(m_fence12.Get(), m_fence_value, 500);

    if (m_setup_mutex != nullptr && WaitForSingleObject(m_setup_mutex, 250) == WAIT_OBJECT_0) {
        release_shared();
        ReleaseMutex(m_setup_mutex);
    } else {
        release_shared();
    }

    m_vs.Reset();
    m_ps.Reset();
    m_sampler.Reset();
    m_rasterizer.Reset();
    m_fence11.Reset();
    m_fence12.Reset();

    if (m_fence_handle != nullptr) {
        CloseHandle(m_fence_handle);
        m_fence_handle = nullptr;
    }

    if (m_ctx11 != nullptr) {
        m_ctx11->ClearState();
        m_ctx11->Flush();
    }

    m_ctx11.Reset();
    m_dev11.Reset();
    m_fence_value = 0;
    m_pending_read = false;
    m_d3d11_failed = false; // a new D3D12 device may well work
}
} // namespace vrmod
