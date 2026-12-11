#include <algorithm>
#include <bit>
#include <cstring>
#include <exception>
#include <stdexcept>

#include <d3dcompiler.h>

#include "reframework/API.hpp"

#include "d3d12/D3D12Shaders.hpp"
#include "d3d12/D3D12Util.hpp"

#include "d3d12/D3D12Renderer.hpp"

namespace {
constexpr UINT64 MIN_UPLOAD_BUFFER_SIZE = 256 * 1024;
// Bigger ones are one-offs (an image's first upload): not kept.
constexpr UINT64 MAX_SPARE_BUFFER_SIZE = 16 * 1024 * 1024;
constexpr size_t MAX_SPARE_BUFFERS = 4;

HdrMode mode_for(DXGI_FORMAT format, bool hdr10_supported) {
    // RGBA16 is scRGB wherever it turns up, even on an SDR display: DXGI and DXVK both present it as one.
    if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        return HdrMode::Linear;
    }

    // Nothing but HDR10 uses 10 bits per channel in practice, and no DXGI version can be asked which color space a
    // swap chain is in: what it supports has to decide, which is what a game switches to when it turns HDR on. A
    // game that leaves its 10 bit back buffer in place with HDR off is drawn as HDR10 then, so set_hdr_mode("sdr")
    // is there for it.
    if (format == DXGI_FORMAT_R10G10B10A2_UNORM && hdr10_supported) {
        return HdrMode::Hdr10;
    }

    return HdrMode::Sdr;
}
} // namespace

const char* hdr_mode_name(int mode) {
    switch ((HdrMode)mode) {
    case HdrMode::Linear:
        return "scRGB";
    case HdrMode::Hdr10:
        return "HDR10";
    default:
        return "SDR";
    }
}

const char* dxgi_format_name(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return "R11G11B10_FLOAT";
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return "R16G16B16A16_FLOAT";
    default:
        return "unknown";
    }
}

D3D12Renderer::D3D12Renderer(IDXGISwapChain* swapchain_, ID3D12Device* device_, ID3D12CommandQueue* cmd_queue_)
    : m_swapchain{(IDXGISwapChain3*)swapchain_}
    , m_device{device_}
    , m_cmd_queue{cmd_queue_} {

    // Create RTV descriptor heap
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {};
    rtv_desc.NumDescriptors = DXGI_MAX_SWAP_CHAIN_BUFFERS;
    rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

    if (FAILED(m_device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&m_rtv_heap)))) {
        throw std::runtime_error{"Failed to create RTV descriptor heap"};
    }

    // Create back buffer RTVs
    DXGI_SWAP_CHAIN_DESC swapchain_desc{};

    if (FAILED(m_swapchain->GetDesc(&swapchain_desc))) {
        throw std::runtime_error{"Failed to get swapchain description"};
    }

    if (swapchain_desc.BufferCount > DXGI_MAX_SWAP_CHAIN_BUFFERS) {
        throw std::runtime_error{"Swapchain has more buffers than DXGI allows"};
    }

    for (int i = 0; i < swapchain_desc.BufferCount; i++) {
        // Create a command context for each back buffer.
        // We create one for each because the GPU could be doing work on one while we're recording commands on another,
        // before we submit them to the command queue. If we did not do this, we would run into some race conditions.
        auto cmd_context = std::make_unique<D3D12CommandContext>(m_device.Get());

        if (cmd_context->is_setup()) {
            m_cmd_contexts.push_back(std::move(cmd_context));
        } else {
            throw std::runtime_error{"Failed to create command context"};
        }

        create_backbuffer(i);
    }

    auto backbuffer_desc = m_backbuffers[0]->GetDesc();

    m_width = (int)backbuffer_desc.Width;
    m_height = (int)backbuffer_desc.Height;

    m_srvs = std::make_unique<SrvHeap>(m_device.Get(), SRV_COUNT);
    m_retire = std::make_unique<RetireQueue>(m_device.Get());
    m_textures = std::make_unique<GpuTextures>(m_device.Get(), *m_srvs, *m_retire);
    m_d2d = std::make_unique<D2DPainter>(m_width, m_height);

    m_rtv_format = backbuffer_desc.Format;
    create_pipeline(m_rtv_format);

    // No DXGI version can be asked which color space the swap chain is in, so find out which ones it supports.
    detect_target(true);
}

void D3D12Renderer::create_backbuffer(int index) {
    if (FAILED(m_swapchain->GetBuffer((UINT)index, IID_PPV_ARGS(&m_backbuffers[index])))) {
        throw std::runtime_error{"Failed to get back buffer"};
    }

    m_device->CreateRenderTargetView(m_backbuffers[index].Get(), nullptr, get_cpu_rtv((UINT)index));
}

// What the back buffer holds depends on the game's settings: it turns HDR on and off while it runs.
void D3D12Renderer::detect_target(bool query_support) {
    DXGI_SWAP_CHAIN_DESC1 desc{};

    if (FAILED(m_swapchain->GetDesc1(&desc))) {
        return;
    }

    if (query_support) {
        UINT support{};
        m_hdr10_supported = SUCCEEDED(m_swapchain->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support)) &&
                            support != 0;
    }

    const auto mode = (int)mode_for(desc.Format, m_hdr10_supported);

    if (mode != m_detected_mode.exchange(mode)) {
        log_target();
    }
}

int D3D12Renderer::active_mode() const {
    const auto override_mode = m_mode_override.load();

    return override_mode >= 0 ? override_mode : m_detected_mode.load();
}

float D3D12Renderer::active_white_nits(int mode) const {
    const auto override_nits = m_white_override.load();

    if (override_nits > 0.0f) {
        return override_nits;
    }

    // scRGB's unit is 80 nits, so that's where its white is. HDR10 has no unit: BT.2408's graphics white.
    return mode == (int)HdrMode::Linear ? 80.0f : 203.0f;
}

void D3D12Renderer::log_target() const {
    const auto mode = active_mode();

    reframework::API::get()->log_info(
        "[reframework-d2d] Back buffer %s: drawing as %s with %g nits of white", dxgi_format_name(m_rtv_format), hdr_mode_name(mode),
        active_white_nits(mode));
}

void D3D12Renderer::set_hdr_mode(int mode) {
    if (m_mode_override.exchange(mode) != mode) {
        log_target();
    }
}

void D3D12Renderer::set_hdr_white(float nits) {
    m_white_override = std::clamp(nits, 0.0f, 10000.0f);
}

D3D12Renderer::HdrInfo D3D12Renderer::hdr_info() const {
    HdrInfo info{};

    info.mode = active_mode();
    info.detected = m_detected_mode.load();
    info.format = m_rtv_format;
    info.white_nits = active_white_nits(info.mode);

    return info;
}

bool D3D12Renderer::target_matches(IDXGISwapChain* swapchain) const {
    if (swapchain != static_cast<IDXGISwapChain*>(m_swapchain.Get())) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC desc{};

    if (FAILED(m_swapchain->GetDesc(&desc))) {
        return false;
    }

    return desc.BufferDesc.Format == m_rtv_format && desc.BufferCount == (UINT)m_cmd_contexts.size();
}

D3D12Renderer::~D3D12Renderer() {
    // Give the command contexts priority cleanup before everything else
    // so any command lists can finish executing before destroying everything
    for (auto& cmd_context : m_cmd_contexts) {
        cmd_context->reset();
    }

    m_cmd_contexts.clear();
}

void D3D12Renderer::create_pipeline(DXGI_FORMAT rtv_format) {
    // Create root signature.
    D3D12_DESCRIPTOR_RANGE desc_range{};
    desc_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    desc_range.NumDescriptors = 1;
    desc_range.BaseShaderRegister = 0;
    desc_range.RegisterSpace = 0;
    desc_range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER root_params[3]{};
    root_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    root_params[0].Constants.ShaderRegister = 0;
    root_params[0].Constants.RegisterSpace = 0;
    root_params[0].Constants.Num32BitValues = 16;
    root_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

    root_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    root_params[1].DescriptorTable.NumDescriptorRanges = 1;
    root_params[1].DescriptorTable.pDescriptorRanges = &desc_range;
    root_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    // How the pixel shader has to write its colors for this back buffer.
    root_params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    root_params[2].Constants.ShaderRegister = 1;
    root_params[2].Constants.RegisterSpace = 0;
    root_params[2].Constants.Num32BitValues = 4;
    root_params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    // Clamped: an image's edge doesn't blend with the opposite one.
    D3D12_STATIC_SAMPLER_DESC sampler_desc{};
    sampler_desc.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler_desc.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler_desc.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler_desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler_desc.MipLODBias = 0.0f;
    sampler_desc.MaxAnisotropy = 0;
    sampler_desc.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler_desc.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    sampler_desc.MinLOD = 0.0f;
    sampler_desc.MaxLOD = 0.0f;
    sampler_desc.ShaderRegister = 0;
    sampler_desc.RegisterSpace = 0;

    D3D12_ROOT_SIGNATURE_DESC sig_desc{};
    sig_desc.NumParameters = 3;
    sig_desc.pParameters = root_params;
    sig_desc.NumStaticSamplers = 1;
    sig_desc.pStaticSamplers = &sampler_desc;
    sig_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                     D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

    ComPtr<ID3DBlob> blob{};
    if (FAILED(D3D12SerializeRootSignature(&sig_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr))) {
        throw std::runtime_error{"Failed to serialize root signature"};
    }

    if (FAILED(m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_root_signature)))) {
        throw std::runtime_error{"Failed to create root signature"};
    }

    // Create pipeline state object.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.NodeMask = 1;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.pRootSignature = m_root_signature.Get();
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.NumRenderTargets = 1;
    pso_desc.RTVFormats[0] = rtv_format;
    pso_desc.SampleDesc.Count = 1;
    pso_desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

    ComPtr<ID3DBlob> vertshader_blob{};
    ComPtr<ID3DBlob> pixshader_blob{};

    if (FAILED(D3DCompile(
            D3D12_VERT_SHADER, strlen(D3D12_VERT_SHADER), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vertshader_blob, nullptr))) {
        throw std::runtime_error{"Failed to compile vertex shader"};
    }

    if (FAILED(D3DCompile(
            D3D12_PIX_SHADER, strlen(D3D12_PIX_SHADER), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &pixshader_blob, nullptr))) {
        throw std::runtime_error{"Failed to compile pixel shader"};
    }

    pso_desc.VS = {vertshader_blob->GetBufferPointer(), vertshader_blob->GetBufferSize()};
    pso_desc.PS = {pixshader_blob->GetBufferPointer(), pixshader_blob->GetBufferSize()};

    static D3D12_INPUT_ELEMENT_DESC input_layout[]{
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Vertex, x), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Vertex, u), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, offsetof(Vertex, color), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };

    pso_desc.InputLayout = {input_layout, 3};

    auto& blend = pso_desc.BlendState;
    blend.AlphaToCoverageEnable = false;
    blend.IndependentBlendEnable = false;
    blend.RenderTarget[0].BlendEnable = true;
    blend.RenderTarget[0].LogicOpEnable = false;
    blend.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
    blend.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.RenderTarget[0].LogicOp = D3D12_LOGIC_OP_NOOP;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    auto& raster = pso_desc.RasterizerState;
    raster.FillMode = D3D12_FILL_MODE_SOLID;
    raster.CullMode = D3D12_CULL_MODE_NONE;
    raster.FrontCounterClockwise = false;
    raster.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
    raster.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
    raster.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
    raster.DepthClipEnable = true;
    raster.MultisampleEnable = false;
    raster.AntialiasedLineEnable = false;
    raster.ForcedSampleCount = 0;
    raster.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

    auto& depth = pso_desc.DepthStencilState;
    depth.DepthEnable = false;
    depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    depth.StencilEnable = false;
    depth.FrontFace.StencilFailOp = depth.FrontFace.StencilDepthFailOp = depth.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    depth.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    depth.BackFace = depth.FrontFace;

    if (FAILED(m_device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&m_pipeline_state)))) {
        throw std::runtime_error{"Failed to create pipeline state"};
    }
}

D3D12Renderer::ComPtr<ID3D12Resource> D3D12Renderer::take_upload_buffer(UINT64 size) {
    auto spare = std::find_if(
        m_spare_buffers.begin(), m_spare_buffers.end(), [size](const auto& buffer) { return buffer->GetDesc().Width >= size; });
    if (spare != m_spare_buffers.end()) {
        auto buffer = std::move(*spare);
        m_spare_buffers.erase(spare);
        return buffer;
    }

    const auto rounded = std::bit_ceil(std::max(size, MIN_UPLOAD_BUFFER_SIZE));
    return create_upload_buffer(m_device.Get(), rounded <= MAX_SPARE_BUFFER_SIZE ? rounded : size, "an upload buffer");
}

// Frames already submitted may still draw the previous mesh: its buffer is reused once they're done.
void D3D12Renderer::release_mesh_buffer() {
    if (m_mesh_buffer.resource != nullptr) {
        m_retire->retire([this, buffer = m_mesh_buffer.resource] {
            if (m_spare_buffers.size() < MAX_SPARE_BUFFERS && buffer->GetDesc().Width <= MAX_SPARE_BUFFER_SIZE) {
                m_spare_buffers.push_back(buffer);
            }
        });
    }
    m_mesh_buffer = {};
}

void D3D12Renderer::upload(ID3D12GraphicsCommandList* cmd_list) {
    release_mesh_buffer();

    const auto& vertices = m_mesh.vertices();
    const auto& indices = m_mesh.indices();
    const auto vertex_bytes = (UINT)(vertices.size() * sizeof(Vertex));
    const auto index_bytes = (UINT)(indices.size() * sizeof(uint32_t));
    const auto mesh_bytes = (UINT64)vertex_bytes + index_bytes;
    const auto texture_bytes = m_textures->upload_size();
    if (mesh_bytes + texture_bytes == 0) {
        return;
    }

    auto buffer = take_upload_buffer(mesh_bytes + texture_bytes);
    uint8_t* data{};
    const D3D12_RANGE no_reads{};
    if (FAILED(buffer->Map(0, &no_reads, (void**)&data))) {
        throw std::runtime_error{"Failed to map an upload buffer"};
    }
    std::memcpy(data, vertices.data(), vertex_bytes);
    std::memcpy(data + vertex_bytes, indices.data(), index_bytes);
    m_textures->record_uploads(cmd_list, buffer.Get(), data, mesh_bytes);
    buffer->Unmap(0, nullptr);

    const auto address = buffer->GetGPUVirtualAddress();
    m_mesh_buffer.vertices = {address, vertex_bytes, sizeof(Vertex)};
    m_mesh_buffer.indices = {address + vertex_bytes, index_bytes, DXGI_FORMAT_R32_UINT};
    if (!indices.empty()) {
        m_mesh_buffer.batches = m_mesh.batches();
    }
    m_mesh_buffer.resource = std::move(buffer);
}

void D3D12Renderer::draw_mesh(ID3D12GraphicsCommandList* cmd_list, UINT backbuffer) {
    const auto L = 0.0f;
    const auto R = (float)m_width;
    const auto T = 0.0f;
    const auto B = (float)m_height;
    const float mvp[4][4]{
        {2.0f / (R - L), 0.0f, 0.0f, 0.0f},
        {0.0f, 2.0f / (T - B), 0.0f, 0.0f},
        {0.0f, 0.0f, 0.5f, 0.0f},
        {(R + L) / (L - R), (T + B) / (B - T), 0.5f, 1.0f},
    };

    const auto backbuffer_resource = m_backbuffers[backbuffer].Get();
    const auto to_target = transition(backbuffer_resource, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cmd_list->ResourceBarrier(1, &to_target);

    const auto rtv = get_cpu_rtv(backbuffer);
    cmd_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

    D3D12_VIEWPORT vp{};
    vp.Width = (float)m_width;
    vp.Height = (float)m_height;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    cmd_list->RSSetViewports(1, &vp);

    const D3D12_RECT scissor{0, 0, m_width, m_height};
    cmd_list->RSSetScissorRects(1, &scissor);

    ID3D12DescriptorHeap* heaps[] = {m_srvs->heap()};
    cmd_list->SetDescriptorHeaps(1, heaps);
    cmd_list->SetPipelineState(m_pipeline_state.Get());
    cmd_list->SetGraphicsRootSignature(m_root_signature.Get());
    cmd_list->SetGraphicsRoot32BitConstants(0, 16, mvp, 0);

    // The shader writes the color space the back buffer is in, whatever the scripts wrote theirs in.
    const auto mode = (UINT32)active_mode();
    const auto white_nits = active_white_nits((int)mode);

    UINT32 hud_constants[4]{};
    hud_constants[0] = mode;
    std::memcpy(&hud_constants[1], &white_nits, sizeof(white_nits));
    cmd_list->SetGraphicsRoot32BitConstants(2, 4, hud_constants, 0);

    cmd_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd_list->IASetVertexBuffers(0, 1, &m_mesh_buffer.vertices);
    cmd_list->IASetIndexBuffer(&m_mesh_buffer.indices);

    for (const auto& batch : m_mesh_buffer.batches) {
        if (batch.texture == 0 || batch.index_count == 0) {
            continue; // a texture that couldn't be made
        }
        cmd_list->SetGraphicsRootDescriptorTable(1, {batch.texture});
        cmd_list->DrawIndexedInstanced(batch.index_count, 1, batch.first_index, 0, 0);
    }

    const auto to_present = transition(backbuffer_resource, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    cmd_list->ResourceBarrier(1, &to_present);
}

void D3D12Renderer::render(std::function<void(D2DPainter&)> draw_fn, bool update_d2d) {
    // The game can switch HDR on or off without a device reset, and the back buffer changes with it.
    detect_target(false);

    const auto bb_index = m_swapchain->GetCurrentBackBufferIndex();
    const auto slot = bb_index % m_cmd_contexts.size();
    auto& cmd_context = *m_cmd_contexts[slot];
    auto& cmd_list = cmd_context.begin();

    // If recording throws, discard the list so the next frame starts clean.
    struct AbandonOnThrow {
        D3D12CommandContext& context;
        int exceptions_before{std::uncaught_exceptions()};
        ~AbandonOnThrow() {
            if (std::uncaught_exceptions() > exceptions_before) {
                context.abandon();
            }
        }
    } abandon_on_throw{cmd_context};

    if (update_d2d && draw_fn) {
        m_textures->start_update();
        m_mesh.clear();
        m_d2d->begin(m_mesh, *m_textures);
        try {
            draw_fn(*m_d2d);
        } catch (...) {
            // The previous mesh's textures may be freed now: draw nothing until the next update.
            m_d2d->end();
            m_mesh.clear();
            release_mesh_buffer();
            throw;
        }
        m_d2d->end();

        // If this fails, the uploads stay queued for the next update.
        upload(cmd_list.Get());
    }

    if (!m_mesh_buffer.batches.empty()) {
        draw_mesh(cmd_list.Get(), bb_index);
    }

    // end(...) calls Close() on the command list.
    cmd_context.end(m_cmd_queue.Get());
    m_retire->frame_submitted(m_cmd_queue.Get());
}
