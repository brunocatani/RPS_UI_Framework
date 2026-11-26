#include "PCH.h"

#include "FrameworkRuntime.h"
#include "Logger.h"
#include "render/D3D11StateGuard.h"
#include "render/HostRenderer.h"
#include "render/PanelImGui.h"
#include "render/PanelTextureSize.h"
#include "render/SceneDepthCapture.h"
#include "render/StereoProjection.h"
#include "render/WorldDrawRenderer.h"
#include "render/WorldPanelDepth.h"
#include "NumberOverlayLayout.h"
#include "PointerPanelIntersection.h"
#include "UiSettings.h"
#include "WorldDrawStore.h"

#include <DirectXTK/CommonStates.h>
#include <DirectXTK/Effects.h>
#include <DirectXTK/PrimitiveBatch.h>
#include <DirectXTK/VertexTypes.h>
#include <d3d11_1.h>

namespace rpsui::render
{
    namespace
    {
        using Vertex = DirectX::VertexPositionColorTexture;

        struct PanelGpu
        {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> renderTarget;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> shaderResource;
            std::uint32_t width{ 0 };
            std::uint32_t height{ 0 };
            std::uint64_t lastSeenFrame{ 0 };
            // A number overlay's label, rendered again only when its text or
            // face changes; it goes with the panel's texture.
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> label;
            number_overlay::LabelMetrics labelMetrics{};
            std::array<char, sizeof(api::number_overlay::Presentation::label)> labelText{};
            bool labelHudFace{};
            bool labelFailed{};
        };

        struct Resources
        {
            Microsoft::WRL::ComPtr<ID3D11Device> device;
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
            Microsoft::WRL::ComPtr<ID3D11Device1> device1;
            Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context1;
            Microsoft::WRL::ComPtr<ID3DDeviceContextState> isolatedContextState;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> submittedTexture;
            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> submittedRenderTarget;

            std::unique_ptr<DirectX::CommonStates> commonStates;
            std::unique_ptr<DirectX::BasicEffect> effect;
            std::unique_ptr<DirectX::PrimitiveBatch<Vertex>> batch;
            Microsoft::WRL::ComPtr<ID3D11InputLayout> inputLayout;
            Microsoft::WRL::ComPtr<ID3D11DepthStencilState> worldDepthState;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> digitAtlas;
            number_overlay::InkRows digitInk{};
            bool digitAtlasFailed{};
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> hudAtlas;
            number_overlay::HudAtlasMetrics hudMetrics{};
            bool hudAtlasFailed{};
            std::unordered_map<std::uint64_t, PanelGpu> panelGpu;
            RenderPanelBatch panels;
            world_draw::RenderBatch world;

            bool initialized{ false };
            bool initializationFailed{ false };
            bool depthUnavailable{ false };
            std::uint64_t frameSequence{ 0 };
            std::uint64_t deviceGeneration{ 0 };
            std::chrono::steady_clock::time_point lastFrame{};
            std::chrono::steady_clock::time_point nextDepthWarning{};
            std::array<std::uint64_t, 9> observedComparisons{};
            std::uint64_t comparisonChanges = 0;
            std::uint64_t observedDepthEpoch = 0;
            std::uint64_t reportedDiagnosticEpoch = 0;
            D3D11_COMPARISON_FUNC previousComparison = D3D11_COMPARISON_NEVER;
            std::mutex renderMutex;
        };

        [[nodiscard]] Resources& resources() noexcept
        {
            static auto* value = new Resources();
            return *value;
        }

        void releaseDeviceResources(Resources& state) noexcept
        {
            // ImGui renderers hold device objects; they go with the device.
            panel_imgui::releaseAll();
            state.panelGpu.clear();
            state.batch.reset();
            state.effect.reset();
            state.commonStates.reset();
            state.inputLayout.Reset();
            state.worldDepthState.Reset();
            state.digitAtlas.Reset();
            state.digitAtlasFailed=false;
            state.hudAtlas.Reset();
            state.hudAtlasFailed=false;
            state.submittedRenderTarget.Reset();
            state.submittedTexture.Reset();
            state.isolatedContextState.Reset();
            state.context1.Reset();
            state.device1.Reset();
            state.context.Reset();
            state.device.Reset();
            state.initialized = false;
            state.observedComparisons = {};
            state.comparisonChanges = 0;
            state.observedDepthEpoch = 0;
            state.reportedDiagnosticEpoch = 0;
            state.previousComparison = D3D11_COMPARISON_NEVER;
        }

        [[nodiscard]] bool initialize(
            Resources& state,
            ID3D11Texture2D* submittedTexture) noexcept
        {
            if (!submittedTexture || state.initializationFailed) {
                return false;
            }

            Microsoft::WRL::ComPtr<ID3D11Device> device;
            submittedTexture->GetDevice(device.GetAddressOf());
            if (!device) {
                return false;
            }
            if (state.initialized && state.device.Get() == device.Get()) {
                return true;
            }
            if (state.initialized) {
                releaseDeviceResources(state);
            }

            try {
                state.device = device;
                device->GetImmediateContext(state.context.GetAddressOf());
                if (!state.context) {
                    throw std::runtime_error("immediate D3D11 context unavailable");
                }

                const auto depthDescription = world_panel_depth::readOnlyDescription();
                if (FAILED(device->CreateDepthStencilState(
                        &depthDescription, state.worldDepthState.GetAddressOf()))) {
                    throw std::runtime_error("world-panel depth state unavailable");
                }

                state.commonStates =
                    std::make_unique<DirectX::CommonStates>(device.Get());
                state.effect =
                    std::make_unique<DirectX::BasicEffect>(device.Get());
                state.effect->SetTextureEnabled(true);
                state.effect->SetVertexColorEnabled(true);
                state.effect->SetLightingEnabled(false);
                state.batch =
                    std::make_unique<DirectX::PrimitiveBatch<Vertex>>(
                        state.context.Get());

                const void* bytecode = nullptr;
                std::size_t bytecodeLength = 0;
                state.effect->GetVertexShaderBytecode(
                    &bytecode,
                    &bytecodeLength);
                if (!bytecode || bytecodeLength == 0 ||
                    FAILED(device->CreateInputLayout(
                        Vertex::InputElements,
                        Vertex::InputElementCount,
                        bytecode,
                        bytecodeLength,
                        state.inputLayout.GetAddressOf()))) {
                    throw std::runtime_error(
                        "world-panel input layout unavailable");
                }

                (void)state.device.As(&state.device1);
                (void)state.context.As(&state.context1);
                if (state.device1 && state.context1) {
                    constexpr std::array featureLevels{
                        D3D_FEATURE_LEVEL_11_1,
                        D3D_FEATURE_LEVEL_11_0,
                        D3D_FEATURE_LEVEL_10_1,
                        D3D_FEATURE_LEVEL_10_0,
                    };
                    D3D_FEATURE_LEVEL selected{};
                    if (FAILED(state.device1->CreateDeviceContextState(
                            0,
                            featureLevels.data(),
                            static_cast<UINT>(featureLevels.size()),
                            D3D11_SDK_VERSION,
                            __uuidof(ID3D11Device),
                            &selected,
                            state.isolatedContextState.GetAddressOf()))) {
                        state.isolatedContextState.Reset();
                        log::warn(
                            "RPS UI Framework will use bounded D3D11 state restoration");
                    }
                }

                ++state.deviceGeneration;
                state.frameSequence = 0;
                state.lastFrame = std::chrono::steady_clock::now();
                state.initialized = true;
                log::info(
                    "RPS UI Framework D3D11 compositor initialized (device generation {})",
                    state.deviceGeneration);
                return true;
            } catch (const std::exception& error) {
                log::critical(
                    "RPS UI Framework renderer initialization failed: {}",
                    error.what());
            } catch (...) {
                log::critical(
                    "RPS UI Framework renderer initialization failed");
            }
            releaseDeviceResources(state);
            state.initializationFailed = true;
            return false;
        }

        [[nodiscard]] DXGI_FORMAT renderTargetFormat(
            DXGI_FORMAT format) noexcept
        {
            switch (format) {
            case DXGI_FORMAT_R8G8B8A8_TYPELESS:
                return DXGI_FORMAT_R8G8B8A8_UNORM;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:
                return DXGI_FORMAT_B8G8R8A8_UNORM;
            case DXGI_FORMAT_B8G8R8X8_TYPELESS:
                return DXGI_FORMAT_B8G8R8X8_UNORM;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS:
                return DXGI_FORMAT_R10G10B10A2_UNORM;
            case DXGI_FORMAT_R16G16B16A16_TYPELESS:
                return DXGI_FORMAT_R16G16B16A16_FLOAT;
            default:
                return format;
            }
        }

        [[nodiscard]] bool ensureSubmittedRenderTarget(
            Resources& state,
            ID3D11Texture2D* texture,
            const D3D11_TEXTURE2D_DESC& description) noexcept
        {
            if (description.ArraySize != 1 ||
                description.MipLevels == 0 ||
                (description.BindFlags & D3D11_BIND_RENDER_TARGET) == 0) {
                return false;
            }
            if (state.submittedTexture.Get() == texture &&
                state.submittedRenderTarget) {
                return true;
            }
            state.submittedRenderTarget.Reset();
            state.submittedTexture.Reset();

            D3D11_RENDER_TARGET_VIEW_DESC view{};
            view.Format = renderTargetFormat(description.Format);
            view.ViewDimension =
                description.SampleDesc.Count > 1 ?
                D3D11_RTV_DIMENSION_TEXTURE2DMS :
                D3D11_RTV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipSlice = 0;
            if (FAILED(state.device->CreateRenderTargetView(
                    texture,
                    &view,
                    state.submittedRenderTarget.GetAddressOf()))) {
                return false;
            }
            state.submittedTexture = texture;
            return true;
        }

        // Number overlays draw at their layout size: their digits are large
        // shapes on a few centimetres of world. Every other panel follows
        // its size in the world at the player's sharpness.
        [[nodiscard]] panel_texture::Extent panelExtent(const RenderPanelSnapshot& panel, float sharpness) noexcept
        {
            if (panel.numberOverlay)
                return { static_cast<std::uint32_t>(panel.layoutWidth), static_cast<std::uint32_t>(panel.layoutHeight) };
            return panel_texture::size(panel.layoutWidth, panel.layoutHeight, panel.pose.physicalWidth,
                panel.pose.physicalHeight, panel.defaultPhysicalWidth, sharpness);
        }

        [[nodiscard]] PanelGpu* ensurePanelGpu(
            Resources& state,
            const RenderPanelSnapshot& panel,
            panel_texture::Extent extent) noexcept
        {
            auto& gpu = state.panelGpu[panel.panelHandle];
            if (gpu.texture &&
                gpu.width == extent.width &&
                gpu.height == extent.height) {
                gpu.lastSeenFrame = state.frameSequence;
                return std::addressof(gpu);
            }

            gpu = {};
            // The whole mip chain, regenerated after each draw: the world pass
            // samples it trilinearly and anisotropically.
            D3D11_TEXTURE2D_DESC description{};
            description.Width = extent.width;
            description.Height = extent.height;
            description.MipLevels = panel_texture::mipLevels(extent);
            description.ArraySize = 1;
            description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            description.SampleDesc.Count = 1;
            description.Usage = D3D11_USAGE_DEFAULT;
            description.BindFlags =
                D3D11_BIND_RENDER_TARGET |
                D3D11_BIND_SHADER_RESOURCE;
            description.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            if (FAILED(state.device->CreateTexture2D(
                    &description,
                    nullptr,
                    gpu.texture.GetAddressOf())) ||
                FAILED(state.device->CreateRenderTargetView(
                    gpu.texture.Get(),
                    nullptr,
                    gpu.renderTarget.GetAddressOf())) ||
                FAILED(state.device->CreateShaderResourceView(
                    gpu.texture.Get(),
                    nullptr,
                    gpu.shaderResource.GetAddressOf()))) {
                state.panelGpu.erase(panel.panelHandle);
                return nullptr;
            }
            gpu.width = extent.width;
            gpu.height = extent.height;
            gpu.lastSeenFrame = state.frameSequence;
            return std::addressof(gpu);
        }

        class ScopedPresentationState final
        {
        public:
            explicit ScopedPresentationState(Resources& state) noexcept :
                state_(state)
            {
                if (state_.context1 && state_.isolatedContextState) {
                    state_.context1->SwapDeviceContextState(
                        state_.isolatedContextState.Get(),
                        previous_.GetAddressOf());
                    swapped_ = previous_ != nullptr;
                }
                if (!swapped_ && state_.context) {
                    fallback_.emplace(state_.context.Get());
                }
            }

            ~ScopedPresentationState() noexcept
            {
                fallback_.reset();
                if (!swapped_ ||
                    !state_.context1 ||
                    !previous_) {
                    return;
                }
                Microsoft::WRL::ComPtr<ID3DDeviceContextState> uiState;
                state_.context1->SwapDeviceContextState(
                    previous_.Get(),
                    uiState.GetAddressOf());
                if (uiState) {
                    state_.isolatedContextState = std::move(uiState);
                }
            }

            ScopedPresentationState(const ScopedPresentationState&) = delete;
            ScopedPresentationState& operator=(
                const ScopedPresentationState&) = delete;

        private:
            Resources& state_;
            Microsoft::WRL::ComPtr<ID3DDeviceContextState> previous_;
            std::optional<ScopedD3D11State> fallback_;
            bool swapped_{ false };
        };

        [[nodiscard]] Vertex makeVertex(
            const DirectX::XMFLOAT3& position,
            float u,
            float v) noexcept
        {
            return {
                position,
                DirectX::XMFLOAT4{ 1.0f, 1.0f, 1.0f, 1.0f },
                DirectX::XMFLOAT2{ u, v },
            };
        }

        [[nodiscard]] bool drawWorldPanel(
            Resources& state,
            const RenderPanelSnapshot& panel,
            ID3D11ShaderResourceView* shaderResource,
            const StereoProjection::Snapshot& projection,
            const SceneDepthCapture::FrameDepth& depth,
            const D3D11_TEXTURE2D_DESC& outputDescription) noexcept
        {
            auto* depthState = state.worldDepthState.Get();
            if (!depthState ||
                !shaderResource ||
                outputDescription.Width < 2 ||
                (outputDescription.Width % 2) != 0) {
                return false;
            }

            // A Curved panel is drawn as flat pieces side by side, one for each 2 degrees of its curve
            // as Mods Config FO4 VR's menu is, each corner on the surface the pointer meets.
            namespace surface = pointer_panel_intersection;
            const auto& pose = panel.pose;
            const surface::Panel shape{
                .center = { pose.center[0], pose.center[1], pose.center[2] },
                .right = { pose.right[0], pose.right[1], pose.right[2] },
                .up = { pose.up[0], pose.up[1], pose.up[2] },
                .front = { pose.front[0], pose.front[1], pose.front[2] },
                .width = pose.physicalWidth,
                .height = pose.physicalHeight,
                .curveRadius = api::framework::hasPanelFlag(panel.flags, api::framework::PanelFlag::Curved) ?
                    settings::current()->panel.curveRadius() : 0.0f,
            };
            constexpr std::size_t kMaximumPieces = 90;
            constexpr float kDegreesPerPiece = 2.0f;
            const float radius = surface::bendRadius(shape);
            const std::size_t pieces = radius > 0.0f ?
                std::clamp<std::size_t>(static_cast<std::size_t>(std::ceil(
                    shape.width / radius * 180.0f / std::numbers::pi_v<float> / kDegreesPerPiece)), 1, kMaximumPieces) :
                1;
            const float halfHeight = shape.height * 0.5f;
            std::array<Vertex, (kMaximumPieces + 1) * 2> vertices{};
            for (std::size_t column = 0; column <= pieces; ++column) {
                const float u = static_cast<float>(column) / static_cast<float>(pieces);
                surface::Vector top{}, bottom{}, right{};
                surface::surfaceAt(shape, (u - 0.5f) * shape.width, halfHeight, top, right);
                surface::surfaceAt(shape, (u - 0.5f) * shape.width, -halfHeight, bottom, right);
                vertices[column * 2] = makeVertex({ top.x, top.y, top.z }, u, 0.0f);
                vertices[column * 2 + 1] = makeVertex({ bottom.x, bottom.y, bottom.z }, u, 1.0f);
            }

            state.context->SetPredication(nullptr, FALSE);
            state.context->HSSetShader(nullptr, nullptr, 0);
            state.context->DSSetShader(nullptr, nullptr, 0);
            state.context->GSSetShader(nullptr, nullptr, 0);
            state.context->IASetInputLayout(state.inputLayout.Get());
            state.context->OMSetBlendState(
                state.commonStates->AlphaBlend(),
                nullptr,
                0xFFFFFFFFu);
            state.context->RSSetState(state.commonStates->CullNone());
            // Panels are often seen at an angle and from afar.
            auto* sampler = state.commonStates->AnisotropicClamp();
            state.context->PSSetSamplers(0, 1, &sampler);

            auto* output = state.submittedRenderTarget.Get();
            state.context->OMSetRenderTargets(
                1,
                &output,
                depth.view.Get());
            state.effect->SetTexture(shaderResource);
            state.effect->SetView(DirectX::XMMatrixIdentity());

            const float eyeWidth =
                static_cast<float>(outputDescription.Width / 2);
            for (std::size_t eye = 0; eye < 2; ++eye) {
                D3D11_VIEWPORT viewport{};
                viewport.TopLeftX = eye == 0 ? 0.0f : eyeWidth;
                viewport.Width = eyeWidth;
                viewport.Height =
                    static_cast<float>(outputDescription.Height);
                viewport.MinDepth = world_panel_depth::kMinDepth;
                viewport.MaxDepth = world_panel_depth::kMaxDepth;
                state.context->RSSetViewports(1, &viewport);
                state.context->OMSetDepthStencilState(depthState, 0);

                const auto& origin = projection.origin[eye];
                state.effect->SetWorld(
                    DirectX::XMMatrixTranslation(
                        -origin.x,
                        -origin.y,
                        -origin.z));
                state.effect->SetProjection(
                    DirectX::XMLoadFloat4x4(
                        &projection.composite[eye]));
                state.effect->Apply(state.context.Get());
                state.batch->Begin();
                for (std::size_t column = 0; column < pieces; ++column) {
                    state.batch->DrawQuad(
                        vertices[column * 2],
                        vertices[column * 2 + 2],
                        vertices[column * 2 + 3],
                        vertices[column * 2 + 1]);
                }
                state.batch->End();
            }
            state.effect->SetTexture(nullptr);
            return true;
        }

        void reportDepthState(
            Resources& state,
            const SceneDepthCapture::FrameDepth& depth,
            const D3D11_TEXTURE2D_DESC& submittedDescription) noexcept
        {
            const auto now = std::chrono::steady_clock::now();
            if (depth.IsValid()) {
                if (state.depthUnavailable) {
                    state.depthUnavailable = false;
                    log::info(
                        "RPS UI Framework scene-depth composition recovered");
                }
                return;
            }
            state.depthUnavailable = true;
            if (now >= state.nextDepthWarning) {
                state.nextDepthWarning =
                    now + std::chrono::seconds(5);
                SceneDepthCapture::ReportUnavailable(depth, submittedDescription);
            }
        }

        void reportProjection(const char* phase, std::uint64_t epoch,
            const StereoProjection::Snapshot& projection) noexcept
        {
            for (std::size_t eye = 0; eye < 2; ++eye) {
                const auto& o = projection.origin[eye];
                const auto& m = projection.composite[eye];
                log::info("RPS UI occlusion projection: epoch={} phase={} eye={} root=0x{:X} records=0x{:X} "
                    "origin=({:.7g},{:.7g},{:.7g}) matrixRows=[{:.7g},{:.7g},{:.7g},{:.7g};"
                    "{:.7g},{:.7g},{:.7g},{:.7g};{:.7g},{:.7g},{:.7g},{:.7g};{:.7g},{:.7g},{:.7g},{:.7g}]",
                    epoch, phase, eye, projection.sourceRoot, projection.sourceRecords, o.x, o.y, o.z,
                    m._11, m._12, m._13, m._14, m._21, m._22, m._23, m._24,
                    m._31, m._32, m._33, m._34, m._41, m._42, m._43, m._44);
            }
        }

        bool reportOcclusionSample(Resources& state, const SceneDepthCapture::FrameDepth& depth,
            const D3D11_TEXTURE2D_DESC& output, const StereoProjection::Snapshot* projection) noexcept
        {
            // Count every accepted epoch so a brief comparison change is visible
            // even between the one-second samples. All state owns renderMutex.
            if (state.observedDepthEpoch != depth.frameEpoch) {
                if (state.observedDepthEpoch && state.previousComparison != depth.sourceComparison)
                    ++state.comparisonChanges;
                state.observedDepthEpoch = depth.frameEpoch;
                state.previousComparison = depth.sourceComparison;
                const auto index = static_cast<std::size_t>(depth.sourceComparison);
                if (index < state.observedComparisons.size()) ++state.observedComparisons[index];
            }
            if (!depth.diagnostic || state.reportedDiagnosticEpoch == depth.frameEpoch) return false;
            state.reportedDiagnosticEpoch = depth.frameEpoch;
            const auto& sample = *depth.diagnostic;
            const auto& counts = state.observedComparisons;
            log::info("RPS UI occlusion sample v2: epoch={} logicalDepth={} depth=0x{:X} submittedColor=0x{:X} "
                "output={}x{} sourceDepthFunc={} uiDepthFunc={} sourceWriteMask={} sourceViewFlags={} sourceStencil={} "
                "comparisonChanges={} framesByFunc[1..8]=[{},{},{},{},{},{},{},{}] "
                "sourceVS=0x{:X} sourceColor=0x{:X} sourceColorSize={}x{} sourceColorFormat={} "
                "captureProjectionValid={} captureProjectionStage={} captureProjectionError={} submitProjectionValid={}",
                depth.frameEpoch, depth.logicalDepth, depth.capturedDepth, depth.submittedTexture,
                output.Width, output.Height, static_cast<unsigned>(depth.sourceComparison),
                static_cast<unsigned>(world_panel_depth::kComparison),
                static_cast<unsigned>(depth.sourceWriteMask), depth.sourceViewFlags, depth.sourceStencilEnabled,
                state.comparisonChanges, counts[1], counts[2], counts[3], counts[4], counts[5], counts[6], counts[7], counts[8],
                sample.vertexShader, sample.colorTexture, sample.colorDescription.Width, sample.colorDescription.Height,
                static_cast<unsigned>(sample.colorDescription.Format), sample.projectionValid,
                static_cast<unsigned>(sample.projectionFailure.stage), sample.projectionFailure.win32Error, projection != nullptr);
            state.observedComparisons = {};
            state.comparisonChanges = 0;
            const auto count = (std::min)(sample.viewportCount, static_cast<UINT>(sample.viewports.size()));
            log::info("RPS UI occlusion viewports: epoch={} captureCount={} UI=two-horizontal-halves UIdepthRange=[0,1]",
                depth.frameEpoch, sample.viewportCount);
            for (UINT index = 0; index < count; ++index) {
                const auto& v = sample.viewports[index];
                log::info("RPS UI occlusion viewport: epoch={} index={} xy=({},{}) size=({},{}) depthRange=[{},{}]",
                    depth.frameEpoch, index, v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth);
            }
            if (sample.projectionValid) reportProjection("capture", depth.frameEpoch, sample.projection);
            if (projection) reportProjection("submit", depth.frameEpoch, *projection);
            return true;
        }

        void reportPanelProjection(const RenderPanelSnapshot& panel, const StereoProjection::Snapshot& projection,
            std::uint64_t epoch, bool drawn) noexcept
        {
            log::info("RPS UI occlusion panel: epoch={} panel={} drawn={} center=({:.7g},{:.7g},{:.7g}) "
                "right=({:.7g},{:.7g},{:.7g}) up=({:.7g},{:.7g},{:.7g}) size=({},{})",
                epoch, panel.panelHandle, drawn, panel.pose.center[0], panel.pose.center[1], panel.pose.center[2],
                panel.pose.right[0], panel.pose.right[1], panel.pose.right[2],
                panel.pose.up[0], panel.pose.up[1], panel.pose.up[2], panel.pose.physicalWidth, panel.pose.physicalHeight);
            for (std::size_t eye = 0; eye < 2; ++eye) {
                const auto& origin = projection.origin[eye];
                const auto matrix = DirectX::XMLoadFloat4x4(&projection.composite[eye]);
                const auto clipAt = [&](float scale) {
                    const auto relative = DirectX::XMVectorSet(
                        (panel.pose.center[0] - origin.x) * scale,
                        (panel.pose.center[1] - origin.y) * scale,
                        (panel.pose.center[2] - origin.z) * scale, 1.0f);
                    DirectX::XMFLOAT4 clip;
                    DirectX::XMStoreFloat4(&clip, DirectX::XMVector4Transform(relative, matrix));
                    return clip;
                };
                const auto ndcDepth = [](const DirectX::XMFLOAT4& clip) {
                    return std::fabs(clip.w) > 1.0e-7f ? clip.z / clip.w :
                        std::numeric_limits<float>::quiet_NaN();
                };
                const auto center = clipAt(1.0f);
                // Raw probes along the eye-to-panel ray expose the projection's
                // depth direction without assuming ordinary or reversed Z.
                log::info("RPS UI occlusion panel clip: epoch={} panel={} eye={} centerXYZW=({:.7g},{:.7g},{:.7g},{:.7g}) "
                    "rayDepth[half,center,double]=[{:.7g},{:.7g},{:.7g}]",
                    epoch, panel.panelHandle, eye, center.x, center.y, center.z, center.w,
                    ndcDepth(clipAt(0.5f)), ndcDepth(center), ndcDepth(clipAt(2.0f)));
            }
        }

        bool ensureDigitAtlas(Resources& state)
        {
            if (state.digitAtlas) return true;
            if (state.digitAtlasFailed) return false;
            state.digitAtlasFailed=true;
            struct Canvas {
                HDC dc{}; HBITMAP bitmap{}; HFONT font{}; HGDIOBJ oldBitmap{},oldFont{};
                ~Canvas() {
                    if (oldFont) SelectObject(dc,oldFont);
                    if (oldBitmap) SelectObject(dc,oldBitmap);
                    if (font) DeleteObject(font);
                    if (bitmap) DeleteObject(bitmap);
                    if (dc) DeleteDC(dc);
                }
            } canvas;
            constexpr auto width=number_overlay::kGlyphWidth*number_overlay::kGlyphCount;
            constexpr auto height=number_overlay::kGlyphHeight;
            canvas.dc=CreateCompatibleDC(nullptr);
            if (!canvas.dc) return false;
            BITMAPINFO info{};
            info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth=width; info.bmiHeader.biHeight=-static_cast<LONG>(height);
            info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32; info.bmiHeader.biCompression=BI_RGB;
            void* pixels{};
            canvas.bitmap=CreateDIBSection(canvas.dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);
            canvas.font=CreateFontW(-144,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,DEFAULT_PITCH,L"Segoe UI");
            if (!canvas.bitmap || !canvas.font || !pixels) return false;
            canvas.oldBitmap=SelectObject(canvas.dc,canvas.bitmap); canvas.oldFont=SelectObject(canvas.dc,canvas.font);
            std::memset(pixels,0,width*height*4);
            SetBkColor(canvas.dc,RGB(0,0,0)); SetTextColor(canvas.dc,RGB(255,255,255));
            for (unsigned i=0;i<number_overlay::kGlyphCount;++i) {
                const wchar_t digit=static_cast<wchar_t>(L'0'+i);
                RECT rect{static_cast<LONG>(i*number_overlay::kGlyphWidth),0,
                    static_cast<LONG>((i+1)*number_overlay::kGlyphWidth),static_cast<LONG>(height)};
                if (!DrawTextW(canvas.dc,&digit,1,&rect,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX)) return false;
            }
            GdiFlush();
            auto* bytes=static_cast<std::uint8_t*>(pixels);
            // Ink rows let a label's digits match these digits' height.
            unsigned inkTop=height, inkBottom=0;
            for (unsigned i=0;i<width*height;++i) {
                const auto coverage=static_cast<std::uint8_t>((unsigned(bytes[i*4])+bytes[i*4+1]+bytes[i*4+2])/3);
                bytes[i*4]=bytes[i*4+1]=bytes[i*4+2]=bytes[i*4+3]=coverage;
                if (coverage>=128) { inkTop=(std::min)(inkTop,i/width); inkBottom=(std::max)(inkBottom,i/width+1); }
            }
            if (inkBottom<=inkTop) return false;
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width=width; desc.Height=height; desc.MipLevels=1; desc.ArraySize=1;
            desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count=1;
            desc.Usage=D3D11_USAGE_IMMUTABLE; desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA data{pixels,width*4,0};
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            if (FAILED(state.device->CreateTexture2D(&desc,&data,&texture)) ||
                FAILED(state.device->CreateShaderResourceView(texture.Get(),nullptr,&state.digitAtlas))) return false;
            state.digitInk={static_cast<float>(inkTop)/height,static_cast<float>(inkBottom)/height};
            state.digitAtlasFailed=false;
            return true;
        }

        // The Fallout HUD digits: a condensed bold face standing in for the
        // HUD's $MAIN_Font_Bold, which only the game's Scaleform fonts carry.
        // Ink rows and the digit advance are measured from the drawn cells so
        // layout can size quads to the real digit height.
        bool ensureHudAtlas(Resources& state)
        {
            if (state.hudAtlas) return true;
            if (state.hudAtlasFailed) return false;
            state.hudAtlasFailed=true;
            struct Canvas {
                HDC dc{}; HBITMAP bitmap{}; HFONT font{}; HGDIOBJ oldBitmap{},oldFont{};
                ~Canvas() {
                    if (oldFont) SelectObject(dc,oldFont);
                    if (oldBitmap) SelectObject(dc,oldBitmap);
                    if (font) DeleteObject(font);
                    if (bitmap) DeleteObject(bitmap);
                    if (dc) DeleteDC(dc);
                }
            } canvas;
            constexpr auto cellWidth=number_overlay::kHudGlyphWidth, height=number_overlay::kHudGlyphHeight;
            constexpr auto width=cellWidth*number_overlay::kHudCellCount;
            canvas.dc=CreateCompatibleDC(nullptr);
            if (!canvas.dc) return false;
            BITMAPINFO info{};
            info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth=width; info.bmiHeader.biHeight=-static_cast<LONG>(height);
            info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32; info.bmiHeader.biCompression=BI_RGB;
            void* pixels{};
            canvas.bitmap=CreateDIBSection(canvas.dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);
            canvas.font=CreateFontW(-176,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
                OUT_TT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,DEFAULT_PITCH,L"Bahnschrift SemiBold Condensed");
            if (!canvas.bitmap || !canvas.font || !pixels) return false;
            canvas.oldBitmap=SelectObject(canvas.dc,canvas.bitmap); canvas.oldFont=SelectObject(canvas.dc,canvas.font);
            std::array<wchar_t,64> face{};
            GetTextFaceW(canvas.dc,static_cast<int>(face.size()),face.data());
            SIZE extent{};
            if (!GetTextExtentPoint32W(canvas.dc,L"0",1,&extent) || extent.cx<=0 || extent.cx>static_cast<LONG>(cellWidth)) {
                log::error("Numeric overlay HUD face '{}' digit advance {} does not fit its cell",
                    std::filesystem::path(face.data()).string(),extent.cx);
                return false;
            }
            std::memset(pixels,0,width*height*4);
            SetBkColor(canvas.dc,RGB(0,0,0)); SetTextColor(canvas.dc,RGB(255,255,255));
            for (unsigned i=0;i<number_overlay::kGlyphCount;++i) {
                const wchar_t digit=static_cast<wchar_t>(L'0'+i);
                RECT rect{static_cast<LONG>(i*cellWidth),0,static_cast<LONG>((i+1)*cellWidth),static_cast<LONG>(height)};
                if (!DrawTextW(canvas.dc,&digit,1,&rect,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX)) return false;
            }
            GdiFlush();
            auto* bytes=static_cast<std::uint8_t*>(pixels);
            unsigned inkTop=height, inkBottom=0;
            for (unsigned y=0;y<height;++y) {
                for (unsigned x=0;x<cellWidth*number_overlay::kGlyphCount;++x) {
                    const auto* pixel=bytes+(y*width+x)*4;
                    const auto coverage=static_cast<std::uint8_t>((unsigned(pixel[0])+pixel[1]+pixel[2])/3);
                    if (coverage>=128) { inkTop=(std::min)(inkTop,y); inkBottom=(std::max)(inkBottom,y+1); }
                }
            }
            if (inkBottom<=inkTop) {
                log::error("Numeric overlay HUD face '{}' drew no digits",std::filesystem::path(face.data()).string());
                return false;
            }
            for (unsigned i=0;i<width*height;++i) {
                const auto coverage=static_cast<std::uint8_t>((unsigned(bytes[i*4])+bytes[i*4+1]+bytes[i*4+2])/3);
                bytes[i*4]=bytes[i*4+1]=bytes[i*4+2]=bytes[i*4+3]=coverage;
            }
            // The solid cell bars sample; a one-pixel clear border keeps linear
            // filtering inside it from reaching the digit cells.
            for (unsigned y=1;y+1<height;++y) {
                for (unsigned x=cellWidth*number_overlay::kGlyphCount+1;x+1<width;++x) std::memset(bytes+(y*width+x)*4,255,4);
            }
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width=width; desc.Height=height; desc.MipLevels=1; desc.ArraySize=1;
            desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count=1;
            desc.Usage=D3D11_USAGE_IMMUTABLE; desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA data{pixels,width*4,0};
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            if (FAILED(state.device->CreateTexture2D(&desc,&data,&texture)) ||
                FAILED(state.device->CreateShaderResourceView(texture.Get(),nullptr,&state.hudAtlas))) return false;
            state.hudMetrics={static_cast<float>(inkTop)/height,static_cast<float>(inkBottom)/height,
                static_cast<float>(extent.cx)/cellWidth};
            log::info("Numeric overlay HUD face '{}': digit rows {}..{} of {}, advance {} of {}",
                std::filesystem::path(face.data()).string(),inkTop,inkBottom,height,extent.cx,cellWidth);
            state.hudAtlasFailed=false;
            return true;
        }

        /*
         * The overlay's label in the numbers' face (the HUD face or Plain's),
         * one line rendered with GDI into its own texture, coverage in every
         * channel as the atlases store it. The face's digit ink rows are
         * measured on the same canvas, so layout sizes the label by its
         * digits. Rendered again only when the text or face changes; a text
         * that cannot be rendered is logged once and left out until it changes.
         */
        [[nodiscard]] ID3D11ShaderResourceView* ensureLabel(Resources& state,const RenderPanelSnapshot& panel,PanelGpu& gpu)
        {
            const auto& text=panel.numberLook.label;
            if (text[0]=='\0') return nullptr;
            const bool hudFace=panel.numberLook.style!=api::number_overlay::Style::Plain;
            if (gpu.labelText==text && gpu.labelHudFace==hudFace) return gpu.labelFailed ? nullptr : gpu.label.Get();
            gpu.labelText=text; gpu.labelHudFace=hudFace; gpu.label.Reset(); gpu.labelFailed=true;

            std::array<wchar_t,sizeof(api::number_overlay::Presentation::label)> wide{};
            const int converted=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),-1,wide.data(),static_cast<int>(wide.size()));
            if (converted<=1) {
                log::warn("Numeric overlay {} label is not valid UTF-8; it is not drawn",panel.panelHandle);
                return nullptr;
            }
            const int length=converted-1;
            struct Canvas {
                HDC dc{}; HBITMAP bitmap{}; HFONT font{}; HGDIOBJ oldBitmap{},oldFont{};
                ~Canvas() {
                    if (oldFont) SelectObject(dc,oldFont);
                    if (oldBitmap) SelectObject(dc,oldBitmap);
                    if (font) DeleteObject(font);
                    if (bitmap) DeleteObject(bitmap);
                    if (dc) DeleteDC(dc);
                }
            } canvas;
            canvas.dc=CreateCompatibleDC(nullptr);
            canvas.font=hudFace ?
                CreateFontW(-number_overlay::kLabelFontPixels,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
                    OUT_TT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,DEFAULT_PITCH,L"Bahnschrift SemiBold Condensed") :
                CreateFontW(-number_overlay::kLabelFontPixels,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
                    OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,DEFAULT_PITCH,L"Segoe UI");
            if (!canvas.dc || !canvas.font) return nullptr;
            canvas.oldFont=SelectObject(canvas.dc,canvas.font);
            constexpr wchar_t kDigits[]=L"0123456789";
            constexpr int kDigitCount=10;
            SIZE extent{}, digitExtent{};
            if (!GetTextExtentPoint32W(canvas.dc,wide.data(),length,&extent) ||
                !GetTextExtentPoint32W(canvas.dc,kDigits,kDigitCount,&digitExtent) || extent.cx<=0 || extent.cy<=0) return nullptr;
            // Room for glyph overhang past the advance on either side.
            const LONG pad=number_overlay::kLabelFontPixels/4;
            const auto width=static_cast<unsigned>((std::max)(extent.cx,digitExtent.cx)+2*pad);
            const auto height=static_cast<unsigned>((std::max)(extent.cy,digitExtent.cy));
            BITMAPINFO info{};
            info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth=static_cast<LONG>(width); info.bmiHeader.biHeight=-static_cast<LONG>(height);
            info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32; info.bmiHeader.biCompression=BI_RGB;
            void* pixels{};
            canvas.bitmap=CreateDIBSection(canvas.dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);
            if (!canvas.bitmap || !pixels) return nullptr;
            canvas.oldBitmap=SelectObject(canvas.dc,canvas.bitmap);
            SetBkColor(canvas.dc,RGB(0,0,0)); SetTextColor(canvas.dc,RGB(255,255,255));
            auto* bytes=static_cast<std::uint8_t*>(pixels);
            std::memset(pixels,0,static_cast<std::size_t>(width)*height*4);
            if (!TextOutW(canvas.dc,pad,0,kDigits,kDigitCount)) return nullptr;
            GdiFlush();
            unsigned digitTop=height, digitBottom=0;
            for (unsigned i=0;i<width*height;++i) {
                if ((unsigned(bytes[i*4])+bytes[i*4+1]+bytes[i*4+2])/3>=128) {
                    digitTop=(std::min)(digitTop,i/width); digitBottom=(std::max)(digitBottom,i/width+1);
                }
            }
            if (digitBottom<=digitTop) return nullptr;
            std::memset(pixels,0,static_cast<std::size_t>(width)*height*4);
            if (!TextOutW(canvas.dc,pad,0,wide.data(),length)) return nullptr;
            GdiFlush();
            for (unsigned i=0;i<width*height;++i) {
                const auto coverage=static_cast<std::uint8_t>((unsigned(bytes[i*4])+bytes[i*4+1]+bytes[i*4+2])/3);
                bytes[i*4]=bytes[i*4+1]=bytes[i*4+2]=bytes[i*4+3]=coverage;
            }
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width=width; desc.Height=height; desc.MipLevels=1; desc.ArraySize=1;
            desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count=1;
            desc.Usage=D3D11_USAGE_IMMUTABLE; desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA data{pixels,width*4,0};
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            if (FAILED(state.device->CreateTexture2D(&desc,&data,&texture)) ||
                FAILED(state.device->CreateShaderResourceView(texture.Get(),nullptr,&gpu.label))) {
                log::warn("Numeric overlay {} label texture creation failed; it is not drawn",panel.panelHandle);
                return nullptr;
            }
            gpu.labelMetrics={static_cast<float>(width),static_cast<float>(height),static_cast<float>(pad),
                static_cast<float>(extent.cx),static_cast<float>(digitTop),static_cast<float>(digitBottom)};
            gpu.labelFailed=false;
            return gpu.label.Get();
        }

        void beginNumberPass(Resources& state,const RenderPanelSnapshot& panel,ID3D11ShaderResourceView* atlas)
        {
            state.context->SetPredication(nullptr,FALSE);
            state.context->HSSetShader(nullptr,nullptr,0); state.context->DSSetShader(nullptr,nullptr,0); state.context->GSSetShader(nullptr,nullptr,0);
            state.context->IASetInputLayout(state.inputLayout.Get());
            state.context->OMSetBlendState(state.commonStates->AlphaBlend(),nullptr,0xFFFFFFFFu);
            state.context->OMSetDepthStencilState(state.commonStates->DepthNone(),0);
            state.context->RSSetState(state.commonStates->CullNone());
            auto* sampler=state.commonStates->LinearClamp(); state.context->PSSetSamplers(0,1,&sampler);
            state.effect->SetWorld(DirectX::XMMatrixIdentity()); state.effect->SetView(DirectX::XMMatrixIdentity());
            state.effect->SetProjection(DirectX::XMMatrixOrthographicOffCenterRH(0,panel.layoutWidth,panel.layoutHeight,0,0,1));
            state.effect->SetTexture(atlas); state.effect->Apply(state.context.Get());
        }

        // Premultiplied: the atlas stores coverage in every channel.
        DirectX::XMFLOAT4 numberColor(const RenderPanelSnapshot& panel)
        {
            const auto opacity=panel.numberOpacity;
            const auto& rgb=panel.numberLook.color;
            return {rgb[0]*opacity,rgb[1]*opacity,rgb[2]*opacity,opacity};
        }

        // Inside a batch over the HUD atlas, whose eleventh cell is solid.
        void drawChamberCartridge(Resources& state,const RenderPanelSnapshot& panel,const number_overlay::Rect& rect,const DirectX::XMFLOAT4& color)
        {
            constexpr DirectX::XMFLOAT2 solid{number_overlay::kHudSolidU,0.5f};
            const auto cartridge=number_overlay::cartridgeLayout(rect,panel.numberLook.chamber==api::number_overlay::ChamberMarker::Chambered);
            for (std::size_t i=0;i<cartridge.count;++i) {
                const auto& quad=cartridge.quads[i];
                const DirectX::XMFLOAT4 tint{color.x*quad.alpha,color.y*quad.alpha,color.z*quad.alpha,color.w*quad.alpha};
                const auto vertex=[&](const number_overlay::Corner& c) { return Vertex{{c.x,c.y,0},tint,solid}; };
                state.batch->DrawQuad(vertex(quad.corners[0]),vertex(quad.corners[1]),vertex(quad.corners[2]),vertex(quad.corners[3]));
            }
        }

        // Draws the label texture over rect, tinted like the numbers.
        void drawLabel(Resources& state,const RenderPanelSnapshot& panel,ID3D11ShaderResourceView* label,
            const number_overlay::Rect& rect,const DirectX::XMFLOAT4& color)
        {
            if (!label || rect.right<=rect.left || rect.bottom<=rect.top) return;
            beginNumberPass(state,panel,label);
            state.batch->Begin();
            state.batch->DrawQuad(Vertex{{rect.left,rect.top,0},color,{0,0}},Vertex{{rect.right,rect.top,0},color,{1,0}},
                Vertex{{rect.right,rect.bottom,0},color,{1,1}},Vertex{{rect.left,rect.bottom,0},color,{0,1}});
            state.batch->End(); state.effect->SetTexture(nullptr);
        }

        bool renderHudNumberPanel(Resources& state,const RenderPanelSnapshot& panel,PanelGpu& gpu)
        {
            const bool firstAttempt=!state.hudAtlasFailed;
            if (!ensureHudAtlas(state)) {
                if (firstAttempt) log::error("Numeric overlay HUD glyph atlas creation failed");
                return false;
            }
            const bool chamber=panel.numberLook.chamber!=api::number_overlay::ChamberMarker::None;
            auto* label=ensureLabel(state,panel,gpu);
            const auto layout=number_overlay::hudLayout(panel.number,panel.numberLook.secondaryValue,
                panel.numberLook.style==api::number_overlay::Style::HudBracketed,state.hudMetrics,
                panel.layoutWidth,panel.layoutHeight,chamber,label ? &gpu.labelMetrics : nullptr);
            beginNumberPass(state,panel,state.hudAtlas.Get());
            const auto color=numberColor(panel);
            state.batch->Begin();
            for (std::size_t i=0;i<layout.glyphCount;++i) {
                const auto& g=layout.glyphs[i];
                state.batch->DrawQuad(Vertex{{g.left,g.top,0},color,{g.u0,g.v0}},Vertex{{g.right,g.top,0},color,{g.u1,g.v0}},
                    Vertex{{g.right,g.bottom,0},color,{g.u1,g.v1}},Vertex{{g.left,g.bottom,0},color,{g.u0,g.v1}});
            }
            constexpr DirectX::XMFLOAT2 solid{number_overlay::kHudSolidU,0.5f};
            for (std::size_t i=0;i<layout.barCount;++i) {
                const auto& b=layout.bars[i];
                state.batch->DrawQuad(Vertex{{b.left,b.top,0},color,solid},Vertex{{b.right,b.top,0},color,solid},
                    Vertex{{b.right,b.bottom,0},color,solid},Vertex{{b.left,b.bottom,0},color,solid});
            }
            if (chamber) drawChamberCartridge(state,panel,layout.cartridge,color);
            state.batch->End(); state.effect->SetTexture(nullptr);
            drawLabel(state,panel,label,layout.label,color);
            return true;
        }

        bool renderNumberPanel(Resources& state,const RenderPanelSnapshot& panel,PanelGpu& gpu)
        {
            if (panel.numberLook.style!=api::number_overlay::Style::Plain) return renderHudNumberPanel(state,panel,gpu);
            const bool firstAttempt=!state.digitAtlasFailed;
            if (!ensureDigitAtlas(state)) {
                if (firstAttempt) log::error("Numeric overlay glyph atlas creation failed");
                return false;
            }
            const auto pixelWidth=panel.layoutWidth, pixelHeight=panel.layoutHeight;
            const bool chamber=panel.numberLook.chamber!=api::number_overlay::ChamberMarker::None;
            auto* label=ensureLabel(state,panel,gpu);
            number_overlay::Layout layout{};
            number_overlay::Rect cartridge{}, labelRect{};
            if (label) {
                const auto placed=number_overlay::plainLabelLayout(panel.number,chamber,state.digitInk,gpu.labelMetrics,pixelWidth,pixelHeight);
                layout=placed.digits; cartridge=placed.cartridge; labelRect=placed.label;
            } else if (chamber) {
                const auto placed=number_overlay::plainChamberLayout(panel.number,pixelWidth,pixelHeight);
                layout=placed.digits; cartridge=placed.cartridge;
            } else {
                layout=number_overlay::layout(panel.number,pixelWidth,pixelHeight);
            }
            beginNumberPass(state,panel,state.digitAtlas.Get());
            const auto color=numberColor(panel);
            state.batch->Begin();
            for (std::size_t i=0;i<layout.count;++i) {
                const auto& g=layout.glyphs[i];
                state.batch->DrawQuad(Vertex{{g.left,g.top,0},color,{g.u0,0}},Vertex{{g.right,g.top,0},color,{g.u1,0}},
                    Vertex{{g.right,g.bottom,0},color,{g.u1,1}},Vertex{{g.left,g.bottom,0},color,{g.u0,1}});
            }
            state.batch->End(); state.effect->SetTexture(nullptr);
            // The digit atlas has no solid cell. The digits stand when the HUD
            // atlas cannot be built: the marker is the optional part.
            if (chamber && ensureHudAtlas(state)) {
                beginNumberPass(state,panel,state.hudAtlas.Get());
                state.batch->Begin();
                drawChamberCartridge(state,panel,cartridge,color);
                state.batch->End(); state.effect->SetTexture(nullptr);
            }
            drawLabel(state,panel,label,labelRect,color);
            return true;
        }

        [[nodiscard]] bool renderConsumerPanel(
            Resources& state,
            const RenderPanelSnapshot& panel,
            PanelGpu& gpu,
            float deltaSeconds) noexcept
        {
            // Each panel's drawing gets its own state boundary.
            ScopedD3D11State consumerState(state.context.Get());
            auto* renderTarget = gpu.renderTarget.Get();
            state.context->OMSetRenderTargets(
                1,
                &renderTarget,
                nullptr);
            D3D11_VIEWPORT viewport{};
            viewport.Width = static_cast<float>(gpu.width);
            viewport.Height = static_cast<float>(gpu.height);
            viewport.MinDepth = 0.0f;
            viewport.MaxDepth = 1.0f;
            state.context->RSSetViewports(1, &viewport);
            std::array clear{
                0.035f,
                0.043f,
                0.055f,
                1.0f,
            };
            if (api::framework::hasPanelFlag(panel.flags, api::framework::PanelFlag::Transparent)) clear.fill(0.0f);
            state.context->ClearRenderTargetView(
                renderTarget,
                clear.data());

            if (panel.numberOverlay) return renderNumberPanel(state, panel, gpu);
            return panel_imgui::drawPanel(state.device.Get(), state.context.Get(), state.deviceGeneration,
                state.frameSequence, panel, renderTarget, gpu.width, gpu.height, deltaSeconds);
        }
    }

    void RenderSubmittedTexture(ID3D11Texture2D* texture) noexcept
    {
        if (!texture) {
            return;
        }
        auto& state = resources();
        std::unique_lock renderLock(
            state.renderMutex,
            std::try_to_lock);
        if (!renderLock.owns_lock()) return;
        // Unregistered panels' ImGui contexts end here, on the thread that owns them.
        panel_imgui::collectRetired();
        auto& panels = state.panels;
        FrameworkRuntime::get().snapshotRenderPanels(panels);
        // World drawing needs neither an open panel nor scene depth. Late
        // producers submit from their frame callbacks before the snapshot.
        // Callbacks run before the counter advances, so their submissions
        // (stamped with currentFrame) cover exactly this frame per leased frame.
        const auto worldFrame = world_draw::currentFrame() + 1;
        world_draw::store().runFrameCallbacks(worldFrame);
        (void)world_draw::advanceFrame();
        const bool hasWorld = world_draw::store().snapshot(worldFrame, state.world);
        if (panels.empty()) {
            state.panelGpu.clear();
            if (!hasWorld) return;
        }
        if (!initialize(state, texture)) {
            return;
        }

        D3D11_TEXTURE2D_DESC outputDescription{};
        texture->GetDesc(&outputDescription);
        if (outputDescription.Width == 0 ||
            outputDescription.Height == 0 ||
            !ensureSubmittedRenderTarget(
                state,
                texture,
                outputDescription)) {
            return;
        }

        SceneDepthCapture::FrameDepth depth{};
        bool drawPanels = !panels.empty();
        if (drawPanels) {
            depth = SceneDepthCapture::AcquireForSubmittedTarget(
                texture,
                outputDescription);
            reportDepthState(state, depth, outputDescription);
            drawPanels = depth.IsValid();
        }
        if (!drawPanels && !hasWorld) {
            return;
        }

        StereoProjection::Snapshot projection{};
        const bool projectionValid = StereoProjection::CaptureSnapshot(projection);
        const bool traceSample = drawPanels && reportOcclusionSample(state, depth, outputDescription,
            projectionValid ? &projection : nullptr);
        if (!projectionValid) {
            return;
        }

        ScopedPresentationState presentationState(state);
        if (drawPanels) {
            const auto now = std::chrono::steady_clock::now();
            const float deltaSeconds = std::clamp(
                std::chrono::duration<float>(
                    now - state.lastFrame).count(),
                1.0f / 240.0f,
                0.1f);
            state.lastFrame = now;
            ++state.frameSequence;
            const float sharpness = settings::current()->sharpness;

            for (const auto& panel : panels) {
                PanelCallbackScope callbackScope(panel.callbackGate);
                if (!callbackScope) continue;
                auto* gpu = ensurePanelGpu(state, panel, panelExtent(panel, sharpness));
                if (!gpu) {
                    if (traceSample) reportPanelProjection(panel, projection, depth.frameEpoch, false);
                    continue;
                }
                if (!renderConsumerPanel(
                        state,
                        panel,
                        *gpu,
                        deltaSeconds)) {
                    if (traceSample) reportPanelProjection(panel, projection, depth.frameEpoch, false);
                    continue;
                }
                // The panel's render target is unbound once its drawing scope ended.
                state.context->GenerateMips(gpu->shaderResource.Get());
                const bool drawn = drawWorldPanel(
                    state,
                    panel,
                    gpu->shaderResource.Get(),
                    projection,
                    depth,
                    outputDescription);
                if (traceSample) reportPanelProjection(panel, projection, depth.frameEpoch, drawn);
            }

            for (auto it = state.panelGpu.begin();
                 it != state.panelGpu.end();) {
                if (it->second.lastSeenFrame != state.frameSequence) {
                    it = state.panelGpu.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (hasWorld) {
            WorldDrawRenderer::Draw(state.device.Get(), state.context.Get(), state.submittedRenderTarget.Get(),
                outputDescription, projection, state.world, worldFrame);
        }
    }

    void Shutdown() noexcept
    {
        auto& state = resources();
        std::scoped_lock lock(state.renderMutex);
        state.panels.clear();
        state.world.clear();
        WorldDrawRenderer::ReleaseDeviceResources();
        releaseDeviceResources(state);
        SceneDepthCapture::Reset();
    }
}
