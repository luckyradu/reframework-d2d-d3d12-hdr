#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl.h>

#include "d3d12/D3D12CommandContext.hpp"

#include "d3d12/D3D12Util.hpp"
#include "d3d12/GpuTextures.hpp"
#include "draw/D2DPainter.hpp"
#include "draw/Mesh.hpp"

// How the game's back buffer stores color.
enum class HdrMode : int {
    Sdr,    // Gamma-encoded sRGB, drawn as the scripts write it.
    Linear, // scRGB: linear light, where 1.0 is 80 nits.
    Hdr10,  // PQ-encoded BT.2020, where 1.0 is 10000 nits.
};

const char* hdr_mode_name(int mode);
const char* dxgi_format_name(DXGI_FORMAT format);

// An update builds a mesh; every frame until the next one draws it into the back buffer.
class D3D12Renderer {
public:
    static constexpr int SRV_COUNT = 4096;

    D3D12Renderer(IDXGISwapChain* swapchain_, ID3D12Device* device_, ID3D12CommandQueue* cmd_queue_);
    virtual ~D3D12Renderer();

    void render(std::function<void(D2DPainter&)> draw_fn, bool update_d2d);

    auto& get_d2d() { return m_d2d; }

    // -1 follows what the swap chain says, otherwise an HdrMode.
    void set_hdr_mode(int mode);
    // 0 follows the mode's usual paper white.
    void set_hdr_white(float nits);

    struct HdrInfo {
        int mode{};     // drawn with
        int detected{}; // what the swap chain says
        DXGI_FORMAT format{};
        float white_nits{};
    };
    HdrInfo hdr_info() const;

    // False once the game has a swap chain or a back buffer format other than the one this was built for.
    bool target_matches(IDXGISwapChain* swapchain) const;

private:
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    // The last update's upload buffer: the mesh, then the texture pixels.
    struct MeshBuffer {
        ComPtr<ID3D12Resource> resource{};
        D3D12_VERTEX_BUFFER_VIEW vertices{};
        D3D12_INDEX_BUFFER_VIEW indices{};
        std::vector<Mesh::Batch> batches{};
    };

    void create_pipeline(DXGI_FORMAT rtv_format);
    void create_backbuffer(int index);
    void detect_target(bool query_support);
    void release_mesh_buffer();
    void upload(ID3D12GraphicsCommandList* cmd_list);
    ComPtr<ID3D12Resource> take_upload_buffer(UINT64 size);
    void draw_mesh(ID3D12GraphicsCommandList* cmd_list, UINT backbuffer);

    int active_mode() const;
    float active_white_nits(int mode) const;
    void log_target() const;

    ComPtr<IDXGISwapChain3> m_swapchain{};
    ComPtr<ID3D12Device> m_device{};
    ComPtr<ID3D12CommandQueue> m_cmd_queue{};

    ComPtr<ID3D12DescriptorHeap> m_rtv_heap{};
    // As many as DXGI allows: frame generation can use more than the usual 2 or 3.
    ComPtr<ID3D12Resource> m_backbuffers[DXGI_MAX_SWAP_CHAIN_BUFFERS]{};

    ComPtr<ID3D12RootSignature> m_root_signature{};
    ComPtr<ID3D12PipelineState> m_pipeline_state{};

    std::vector<std::unique_ptr<D3D12CommandContext>> m_cmd_contexts{};

    // In this order: the retire queue frees descriptors, and textures retire through it.
    std::unique_ptr<SrvHeap> m_srvs{};
    std::unique_ptr<RetireQueue> m_retire{};
    std::unique_ptr<GpuTextures> m_textures{};

    Mesh m_mesh{};
    MeshBuffer m_mesh_buffer{};
    std::vector<ComPtr<ID3D12Resource>> m_spare_buffers{}; // retired upload buffers, for reuse

    int m_width{};
    int m_height{};

    std::unique_ptr<D2DPainter> m_d2d{};

    // What the swap chain is in, and what the scripts asked for instead.
    DXGI_FORMAT m_rtv_format{DXGI_FORMAT_UNKNOWN};
    bool m_hdr10_supported{};
    std::atomic<int> m_detected_mode{static_cast<int>(HdrMode::Sdr)};
    std::atomic<int> m_mode_override{-1};
    std::atomic<float> m_white_override{0.0f};

    D3D12_CPU_DESCRIPTOR_HANDLE get_cpu_rtv(UINT backbuffer) {
        return {m_rtv_heap->GetCPUDescriptorHandleForHeapStart().ptr +
                backbuffer * m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
    }
};
