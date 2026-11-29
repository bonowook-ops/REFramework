#pragma once

#include <cstdint>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl.h>
#include <windows.h>

namespace vrmod {
// Katanga shared-texture output (Vision Restoration "Katanga" input, Katanga.exe, VRScreenCap).
//
// The stereo pair is composed as a full side-by-side image (2W x H, each eye at its own full
// render size) into a D3D12 texture shared with a private D3D11 device on the same adapter. The
// D3D11 side converts it into a B8G8R8A8 texture with a legacy (KMT) shared handle - the only kind
// Katanga consumers can open - and publishes that handle through the Katanga rendezvous:
//   - "Local\KatangaMappedFile": 8-byte mapped file holding the shared handle (0 = not ready)
//   - "KatangaSetupMutex": held while the shared texture is (re)created
//   - "Local\KatangaFrameReady": auto-reset event signalled once per published frame
// Layout follows the Katanga convention: RIGHT eye on the LEFT half, LEFT eye on the right half.
// The caller composes it that way (eye_swap flipped); this class only moves pixels.
//
// GPU sync: a shared fence orders the two devices both ways - the game queue signals it after
// the compose, the D3D11 context waits on that value before reading and signals again after its
// draw, and the game queue waits for that before the next compose writes the texture again.
// Mirrors the DWO unified AFR mod's Katanga output (Target=3), and the protocol details follow
// oneup03's UU3D Flat3DKatanga.
class Flat3DKatanga {
public:
    static Flat3DKatanga& get();

    // Ensures the shared D3D12 target matches width x height x format and queues a wait on the
    // game queue for the previous frame's D3D11 read. Call while recording, BEFORE the compose
    // into target() is submitted. Returns false (no-op) if anything is unavailable.
    bool begin_frame(ID3D12Device* device, ID3D12CommandQueue* queue, uint32_t width, uint32_t height, DXGI_FORMAT format);

    ID3D12Resource* target() const { return m_tex12.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv() const;

    // Call right after the command list that composed into target() was executed.
    void publish(ID3D12CommandQueue* queue);

    // Device reset: drop every GPU object (rebuilt on the next begin_frame). IPC objects stay.
    void reset();

private:
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    bool setup_ipc();
    bool ensure_d3d11(ID3D12Device* device);
    bool ensure_pipeline();
    bool recreate(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format);
    void release_shared();

    // IPC
    HANDLE m_mmf{nullptr};
    void* m_mmf_view{nullptr};
    HANDLE m_setup_mutex{nullptr};
    HANDLE m_frame_event{nullptr};
    bool m_ipc_ready{false};
    bool m_ipc_failed{false};

    // D3D12 side
    ComPtr<ID3D12Resource> m_tex12{};
    ComPtr<ID3D12DescriptorHeap> m_rtv_heap{};
    ComPtr<ID3D12Fence> m_fence12{};
    HANDLE m_tex_handle{nullptr};
    HANDLE m_fence_handle{nullptr};
    uint64_t m_fence_value{0};
    bool m_pending_read{false}; // the D3D11 side has a read in flight the next compose must wait for

    // D3D11 side
    ComPtr<ID3D11Device5> m_dev11{};
    ComPtr<ID3D11DeviceContext4> m_ctx11{};
    ComPtr<ID3D11Fence> m_fence11{};
    ComPtr<ID3D11Texture2D> m_src11{};
    ComPtr<ID3D11ShaderResourceView> m_src_srv{};
    ComPtr<ID3D11Texture2D> m_out11{};
    ComPtr<ID3D11RenderTargetView> m_out_rtv{};
    HANDLE m_out_handle{nullptr};
    ComPtr<ID3D11VertexShader> m_vs{};
    ComPtr<ID3D11PixelShader> m_ps{};
    ComPtr<ID3D11SamplerState> m_sampler{};
    ComPtr<ID3D11RasterizerState> m_rasterizer{};
    bool m_d3d11_failed{false};

    uint32_t m_width{0};
    uint32_t m_height{0};
    DXGI_FORMAT m_format{DXGI_FORMAT_UNKNOWN};
    uint64_t m_published{0};
};
} // namespace vrmod
