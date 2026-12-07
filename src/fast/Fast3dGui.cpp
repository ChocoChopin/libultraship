#include "fast/Fast3dGui.h"

#include <algorithm>
#include <cmath>

#include "fast/Fast3dWindow.h"
#include "ship/Context.h"
#include "ship/config/ConsoleVariable.h"
#include "fast/backends/gfx_metal.h"
#include "fast/interpreter.h"
#include "fast/backends/gfx_rendering_api.h"
#include "fast/resource/type/Texture.h"
#include "ship/window/gui/resource/GuiTextureFactory.h"
#include "ship/resource/File.h"

#ifdef __APPLE__
#include <SDL_hints.h>
#include <SDL_video.h>
#include <imgui_impl_metal.h>
#include <imgui_impl_sdl2.h>
#else
#include <SDL2/SDL_hints.h>
#include <SDL2/SDL_video.h>
#endif

#if defined(__ANDROID__) || defined(__IOS__)
#include "ship/port/mobile/MobileImpl.h"
#endif

#ifdef ENABLE_OPENGL
#include <imgui_impl_opengl3.h>
#include <imgui_impl_sdl2.h>
#endif

#if defined(ENABLE_DX11) || defined(ENABLE_DX12)
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

// NOLINTNEXTLINE
IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
#endif

namespace Fast {

#ifdef ENABLE_DX11
struct GameScalingDX11 {
    Microsoft::WRL::ComPtr<ID3D11PixelShader> shader;
    Microsoft::WRL::ComPtr<ID3D11Buffer> parameters;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> resizeShader;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> outputImage;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outputWrite;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    float sharpness = 4.0f;
    float uploadedSharpness = 0.0f;

    bool Init(ID3D11Device* device) {
        // Themaister's public-domain RetroArch sharp-bilinear.glsl, manual prescale mode.
        // https://github.com/libretro/glsl-shaders/blob/master/interpolation/shaders/sharp-bilinear.glsl
        static constexpr char source[] = R"HLSL(
            Texture2D imageTexture : register(t0);
            SamplerState linearClamp : register(s0);
            cbuffer ScalingParameters : register(b13) { float prescale; };

            float4 main(float4 position : SV_POSITION, float4 color : COLOR0, float2 uv : TEXCOORD0) : SV_Target {
                uint width, height;
                imageTexture.GetDimensions(width, height);
                float2 sourceSize = float2(width, height);
                float2 texel = uv * sourceSize;
                float2 centerDistance = frac(texel) - 0.5;
                float regionRange = 0.5 - 0.5 / prescale;
                float2 fraction = (centerDistance - clamp(centerDistance, -regionRange, regionRange)) * prescale + 0.5;
                float2 sampleUV = (floor(texel) + fraction) / sourceSize;
                return float4(imageTexture.Sample(linearClamp, sampleUV).rgb, 1.0) * color;
            }
        )HLSL";
        HMODULE compiler = LoadLibraryW(L"D3DCompiler_47.dll");
        if (!compiler) return false;
        auto compile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler, "D3DCompile"));
        Microsoft::WRL::ComPtr<ID3DBlob> program;
        const HRESULT result = compile ? compile(source, sizeof(source) - 1, "Sharp Bilinear", nullptr,
            nullptr, "main", "ps_4_0", 0, 0, program.GetAddressOf(), nullptr) : E_FAIL;
        if (compile && device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0) {
            // Integrate each output pixel over its source footprint. Fractional
            // coverage at the edges also handles noninteger scale ratios.
            static constexpr char resizeSource[] = R"HLSL(
                Texture2D<float4> sourceImage : register(t0);
                RWTexture2D<float4> outputImage : register(u0);

                [numthreads(8, 8, 1)]
                void main(uint3 thread : SV_DispatchThreadID) {
                    uint2 sourceSize, outputSize;
                    sourceImage.GetDimensions(sourceSize.x, sourceSize.y);
                    outputImage.GetDimensions(outputSize.x, outputSize.y);
                    if (any(thread.xy >= outputSize)) return;

                    float2 ratio = float2(sourceSize) / outputSize;
                    float2 center = (thread.xy + 0.5) * ratio;
                    // A one-texel footprint gives bilinear sampling on axes
                    // that grow. Shrinking axes average all covered texels.
                    float2 footprint = max(ratio, 1.0);
                    float2 low = center - footprint * 0.5;
                    float2 high = center + footprint * 0.5;
                    int2 first = int2(floor(low));
                    int2 end = int2(ceil(high));
                    int2 lastSource = int2(sourceSize) - 1;
                    float4 sum = 0;
                    for (int y = first.y; y < end.y; ++y) {
                        float weightY = min(high.y, y + 1.0) - max(low.y, float(y));
                        for (int x = first.x; x < end.x; ++x) {
                            float weightX = min(high.x, x + 1.0) - max(low.x, float(x));
                            int2 samplePos = clamp(int2(x, y), int2(0, 0), lastSource);
                            sum += sourceImage.Load(int3(samplePos, 0)) * (weightX * weightY);
                        }
                    }
                    outputImage[thread.xy] = sum / (footprint.x * footprint.y);
                }
            )HLSL";
            Microsoft::WRL::ComPtr<ID3DBlob> resizeProgram;
            if (FAILED(compile(resizeSource, sizeof(resizeSource) - 1, "Game Output Resize", nullptr, nullptr,
                               "main", "cs_5_0", 0, 0, resizeProgram.GetAddressOf(), nullptr)) ||
                FAILED(device->CreateComputeShader(resizeProgram->GetBufferPointer(), resizeProgram->GetBufferSize(),
                                                   nullptr, resizeShader.GetAddressOf()))) {
                SPDLOG_WARN("Could not initialize DirectX 11 game output resizing");
            }
        }
        FreeLibrary(compiler);
        if (FAILED(result) || FAILED(device->CreatePixelShader(program->GetBufferPointer(), program->GetBufferSize(),
                                                               nullptr, shader.GetAddressOf()))) return false;

        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = 16;
        buffer.Usage = D3D11_USAGE_DEFAULT;
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(device->CreateBuffer(&buffer, nullptr, parameters.GetAddressOf()))) return false;

        D3D11_SAMPLER_DESC desc{};
        desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
        desc.MaxAnisotropy = 1;
        desc.MaxLOD = D3D11_FLOAT32_MAX;
        return SUCCEEDED(device->CreateSamplerState(&desc, sampler.GetAddressOf()));
    }

    ID3D11ShaderResourceView* Resize(ID3D11Device* device, ID3D11DeviceContext* context,
                                    ID3D11ShaderResourceView* source, uint32_t width, uint32_t height) {
        if (width != outputWidth || height != outputHeight) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> image;
            Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> write;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, texture.GetAddressOf())) ||
                FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, image.GetAddressOf())) ||
                FAILED(device->CreateUnorderedAccessView(texture.Get(), nullptr, write.GetAddressOf()))) {
                return nullptr;
            }
            outputImage = std::move(image);
            outputWrite = std::move(write);
            outputWidth = width;
            outputHeight = height;
            Microsoft::WRL::ComPtr<ID3D11Resource> resource;
            source->GetResource(resource.GetAddressOf());
            Microsoft::WRL::ComPtr<ID3D11Texture2D> inputTexture;
            if (SUCCEEDED(resource.As(&inputTexture))) {
                D3D11_TEXTURE2D_DESC input{};
                inputTexture->GetDesc(&input);
                SPDLOG_INFO("Resizing game output from {}x{} to {}x{}", input.Width, input.Height, width, height);
            }
        }

        context->CSSetShader(resizeShader.Get(), nullptr, 0);
        context->CSSetShaderResources(0, 1, &source);
        context->CSSetUnorderedAccessViews(0, 1, outputWrite.GetAddressOf(), nullptr);
        context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        ID3D11ShaderResourceView* noSource = nullptr;
        ID3D11UnorderedAccessView* noOutput = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &noOutput, nullptr);
        context->CSSetShaderResources(0, 1, &noSource);
        context->CSSetShader(nullptr, nullptr, 0);
        return outputImage.Get();
    }
};
#endif


Fast3dGui::Fast3dGui() : Ship::Gui() {
}

Fast3dGui::Fast3dGui(std::vector<std::shared_ptr<Ship::GuiWindow>> guiWindows) : Ship::Gui(guiWindows) {
}

void Fast3dGui::Init(GuiWindowInitData windowImpl) {
    mImpl = windowImpl;
    Gui::Init();
}

bool Fast3dGui::SupportsViewports() {
#ifdef __linux__
    const char* currentDesktop = std::getenv("XDG_CURRENT_DESKTOP");
    if (currentDesktop && std::string(currentDesktop) == "gamescope") {
        return false;
    }
#endif

#if defined(__ANDROID__) || defined(__IOS__)
    return false;
#endif

    return true;
}

void Fast3dGui::HandleWindowEvents(Fast::WindowEvent event) {
    switch (mImpl.Backend) {
        case WindowBackend::FAST3D_SDL_OPENGL:
        case WindowBackend::FAST3D_SDL_METAL:
            ImGui_ImplSDL2_ProcessEvent(static_cast<const SDL_Event*>(event.Sdl.Event));
#if defined(__ANDROID__) || defined(__IOS__)
            Ship::Mobile::ImGuiProcessEvent(ImGui::GetIO().WantTextInput);
#endif
            break;
#ifdef ENABLE_DX11
        case WindowBackend::FAST3D_DXGI_DX11:
            ImGui_ImplWin32_WndProcHandler(static_cast<HWND>(event.Win32.Handle), event.Win32.Msg, event.Win32.Param1,
                                           event.Win32.Param2);
            break;
#endif
        default:
            break;
    }
}

void Fast3dGui::ImGuiWMInit() {
    switch (mImpl.Backend) {
        case WindowBackend::FAST3D_SDL_OPENGL:
            SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "1");
            if (Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(CVAR_ALLOW_BACKGROUND_INPUTS, 1)) {
                SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
            }
            ImGui_ImplSDL2_InitForOpenGL(static_cast<SDL_Window*>(mImpl.Opengl.Window), mImpl.Opengl.Context);
            break;
#if __APPLE__
        case WindowBackend::FAST3D_SDL_METAL:
            SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "1");
            if (Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(CVAR_ALLOW_BACKGROUND_INPUTS, 1)) {
                SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
            }
            ImGui_ImplSDL2_InitForMetal(static_cast<SDL_Window*>(mImpl.Metal.Window));
            break;
#endif
#if defined(ENABLE_DX11) || defined(ENABLE_DX12)
        case WindowBackend::FAST3D_DXGI_DX11:
            ImGui_ImplWin32_Init(mImpl.Dx11.Window);
            break;
#endif
        default:
            break;
    }

    // Initial gamepad bind once the SDL2 backend exists (no-op for DX/Metal).
    RefreshImGuiGamepads();
}

void Fast3dGui::ImGuiWMShutdown() {
    switch (mImpl.Backend) {
#ifdef ENABLE_OPENGL
        case WindowBackend::FAST3D_SDL_OPENGL:
            ImGui_ImplSDL2_Shutdown();
            break;
#endif
#if __APPLE__
        case WindowBackend::FAST3D_SDL_METAL:
            ImGui_ImplSDL2_Shutdown();
            break;
#endif
#if defined(ENABLE_DX11) || defined(ENABLE_DX12)
        case WindowBackend::FAST3D_DXGI_DX11:
            ImGui_ImplWin32_Shutdown();
            break;
#endif
        default:
            break;
    }
}

void Fast3dGui::ImGuiBackendInit() {
    auto window = Ship::Context::GetRawInstance()->GetWindow();
    mInterpreter = std::dynamic_pointer_cast<Fast3dWindow>(window)->GetInterpreterWeak();
    switch (mImpl.Backend) {
#ifdef ENABLE_OPENGL
        case WindowBackend::FAST3D_SDL_OPENGL:
#ifdef __APPLE__
            ImGui_ImplOpenGL3_Init("#version 410 core");
#elif USE_OPENGLES
            ImGui_ImplOpenGL3_Init("#version 300 es");
#else
            ImGui_ImplOpenGL3_Init("#version 120");
#endif
            break;
#endif

#ifdef __APPLE__
        case WindowBackend::FAST3D_SDL_METAL: {
            GfxRenderingAPIMetal* api = (GfxRenderingAPIMetal*)mInterpreter.lock()->GetCurrentRenderingAPI();
            api->MetalInit(mImpl.Metal.Renderer);
            break;
        }
#endif

#ifdef ENABLE_DX11
        case WindowBackend::FAST3D_DXGI_DX11: {
            auto* device = static_cast<ID3D11Device*>(mImpl.Dx11.Device);
            ImGui_ImplDX11_Init(device, static_cast<ID3D11DeviceContext*>(mImpl.Dx11.DeviceContext));
            auto scaling = std::make_unique<GameScalingDX11>();
            if (scaling->Init(device)) {
                mGameScaling = scaling.release();
                SPDLOG_INFO("Initialized DirectX 11 sharp bilinear output scaling");
            } else {
                SPDLOG_WARN("Could not initialize DirectX 11 sharp bilinear output scaling");
            }
            break;
        }
#endif
        default:
            break;
    }
}

void Fast3dGui::ImGuiBackendShutdown() {
    switch (mImpl.Backend) {
#ifdef ENABLE_OPENGL
        case WindowBackend::FAST3D_SDL_OPENGL:
            ImGui_ImplOpenGL3_Shutdown();
            break;
#endif
#if __APPLE__
        case WindowBackend::FAST3D_SDL_METAL:
            ImGui_ImplMetal_Shutdown();
            break;
#endif
#if defined(ENABLE_DX11) || defined(ENABLE_DX12)
        case WindowBackend::FAST3D_DXGI_DX11:
#ifdef ENABLE_DX11
            delete mGameScaling;
            mGameScaling = nullptr;
#endif
            ImGui_ImplDX11_Shutdown();
            break;
#endif
        default:
            break;
    }
}

void Fast3dGui::ImGuiBackendNewFrame() {
    switch (mImpl.Backend) {
#ifdef ENABLE_OPENGL
        case WindowBackend::FAST3D_SDL_OPENGL:
            ImGui_ImplOpenGL3_NewFrame();
            break;
#endif

#ifdef ENABLE_DX11
        case WindowBackend::FAST3D_DXGI_DX11:
            ImGui_ImplDX11_NewFrame();
            break;
#endif

#ifdef __APPLE__
        case WindowBackend::FAST3D_SDL_METAL: {
            GfxRenderingAPIMetal* api = (GfxRenderingAPIMetal*)mInterpreter.lock()->GetCurrentRenderingAPI();
            api->NewFrame();
            break;
        }
#endif
        default:
            break;
    }
}

void Fast3dGui::ImGuiWMNewFrame() {
    switch (mImpl.Backend) {
        case WindowBackend::FAST3D_SDL_OPENGL:
        case WindowBackend::FAST3D_SDL_METAL:
            ImGui_ImplSDL2_NewFrame();
            break;
#ifdef ENABLE_DX11
        case WindowBackend::FAST3D_DXGI_DX11:
            ImGui_ImplWin32_NewFrame();
            break;
#endif
        default:
            break;
    }
}

// Bind ImGui's SDL2 gamepad backend to the controller(s) the
// ControlDeck has already opened
void Fast3dGui::RefreshImGuiGamepads() {
    if (mImpl.Backend != WindowBackend::FAST3D_SDL_OPENGL && mImpl.Backend != WindowBackend::FAST3D_SDL_METAL) {
        return;
    }

    ImGui_ImplSDL2_SetGamepadMode(ImGui_ImplSDL2_GamepadMode_AutoAll, nullptr, 0);
}

void Fast3dGui::ImGuiRenderDrawData(ImDrawData* data) {
    switch (mImpl.Backend) {
#ifdef ENABLE_OPENGL
        case WindowBackend::FAST3D_SDL_OPENGL:
            ImGui_ImplOpenGL3_RenderDrawData(data);
            break;
#endif

#ifdef __APPLE__
        case WindowBackend::FAST3D_SDL_METAL: {
            GfxRenderingAPIMetal* api = (GfxRenderingAPIMetal*)mInterpreter.lock()->GetCurrentRenderingAPI();
            api->RenderDrawData(data);
            break;
        }
#endif

#ifdef ENABLE_DX11
        case WindowBackend::FAST3D_DXGI_DX11:
            ImGui_ImplDX11_RenderDrawData(data);
            break;
#endif
        default:
            break;
    }
}

void Fast3dGui::DrawFloatingWindows() {
    if (!(ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable)) {
        return;
    }

    // OpenGL requires extra platform handling for the GL context
    if (mImpl.Backend == WindowBackend::FAST3D_SDL_OPENGL && mImpl.Opengl.Context != nullptr) {
        // Backup window and context before calling RenderPlatformWindowsDefault
        SDL_Window* backupCurrentWindow = SDL_GL_GetCurrentWindow();
        SDL_GLContext backupCurrentContext = SDL_GL_GetCurrentContext();

        ImGui::UpdatePlatformWindows();
        ImGui::RenderPlatformWindowsDefault();

        // Restore GL context for next frame
        SDL_GL_MakeCurrent(backupCurrentWindow, backupCurrentContext);
    } else {
#ifdef __APPLE__
        // Metal requires additional frame setup to get ImGui ready for drawing floating windows
        if (mImpl.Backend == WindowBackend::FAST3D_SDL_METAL) {
            GfxRenderingAPIMetal* api = (GfxRenderingAPIMetal*)mInterpreter.lock()->GetCurrentRenderingAPI();
            api->SetupFloatingFrame();
        }
#endif

        ImGui::UpdatePlatformWindows();
        ImGui::RenderPlatformWindowsDefault();
    }
}

void Fast3dGui::CalculateGameViewport() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground;

    ImGui::Begin("Main Game", nullptr, flags);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();

    ImVec2 mainPos = ImGui::GetWindowPos();
    mainPos.x -= mTemporaryWindowPos.x;
    mainPos.y -= mTemporaryWindowPos.y;
    ImVec2 size = ImGui::GetContentRegionAvail();
    const auto interpreter = mInterpreter.lock().get();
    interpreter->mCurDimensions.width = (uint32_t)(size.x * mInterpreter.lock()->mCurDimensions.internal_mul);
    interpreter->mCurDimensions.height = (uint32_t)(size.y * mInterpreter.lock()->mCurDimensions.internal_mul);
    interpreter->mGameWindowViewport.x = (int16_t)mainPos.x;
    interpreter->mGameWindowViewport.y = (int16_t)mainPos.y;
    interpreter->mGameWindowViewport.width = (int16_t)size.x;
    interpreter->mGameWindowViewport.height = (int16_t)size.y;

    if (Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(CVAR_PREFIX_ADVANCED_RESOLUTION ".Enabled",
                                                                           0)) {
        ApplyResolutionChanges();
    }

    switch (Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(CVAR_LOW_RES_MODE, 0)) {
        case 1: { // N64 Mode
            interpreter->mCurDimensions.width = 320;
            interpreter->mCurDimensions.height = 240;
            /*
            const int sw = size.y * 320 / 240;
            mInterpreter.lock()->mGameWindowViewport.x += ((int)size.x - sw) / 2;
            mInterpreter.lock()->mGameWindowViewport.width = sw;*/
            break;
        }
        case 2: { // 240p Widescreen
            constexpr int vertRes = 240;
            interpreter->mCurDimensions.width = vertRes * size.x / size.y;
            interpreter->mCurDimensions.height = vertRes;
            break;
        }
        case 3: { // 480p Widescreen
            constexpr int vertRes = 480;
            interpreter->mCurDimensions.width = vertRes * size.x / size.y;
            interpreter->mCurDimensions.height = vertRes;
            break;
        }
    }

    const auto outputHeight = GetFixedOutputHeight();
    const auto renderWidth = interpreter->mCurDimensions.width;
    const auto renderHeight = interpreter->mCurDimensions.height;
    interpreter->mGameOutputWidth = 0;
    interpreter->mGameOutputHeight = 0;
    if (outputHeight && renderWidth && renderHeight) {
        interpreter->mGameOutputHeight = outputHeight;
        interpreter->mGameOutputWidth = std::clamp(
            static_cast<uint32_t>(std::lround(static_cast<double>(renderWidth) * outputHeight / renderHeight)),
            1u, 8192u);
    }
    ImGui::End();
}

uint32_t Fast3dGui::GetFixedOutputHeight() const {
#ifdef ENABLE_DX11
    if (mImpl.Backend == WindowBackend::FAST3D_DXGI_DX11 && mGameScaling && mGameScaling->resizeShader) {
        const int height = Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(
            CVAR_PREFIX_ADVANCED_RESOLUTION ".OutputHeight", 0);
        if (height > 0) return std::clamp(height, 120, 2160);
    }
#endif
    return 0;
}

void Fast3dGui::DrawGame() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground;

    ImGui::Begin("Main Game", nullptr, flags);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();

    GetGameOverlay()->Draw();

    ImVec2 mainPos = ImGui::GetWindowPos();
    ImVec2 size = ImGui::GetContentRegionAvail();
    ImVec2 pos = ImVec2(0, 0);
    const auto interpreter = mInterpreter.lock().get();
    uint32_t outputWidth = interpreter->mCurDimensions.width;
    uint32_t outputHeight = interpreter->mCurDimensions.height;
    uintptr_t fb = Ship::Context::GetRawInstance()->GetWindow()->GetGfxFrameBuffer();
#ifdef ENABLE_DX11
    if (fb && interpreter->mGameOutputHeight && interpreter->mGameOutputHeight != outputHeight) {
        auto* image = mGameScaling->Resize(static_cast<ID3D11Device*>(mImpl.Dx11.Device),
            static_cast<ID3D11DeviceContext*>(mImpl.Dx11.DeviceContext),
            reinterpret_cast<ID3D11ShaderResourceView*>(fb), interpreter->mGameOutputWidth,
            interpreter->mGameOutputHeight);
        if (image) {
            fb = reinterpret_cast<uintptr_t>(image);
            outputWidth = interpreter->mGameOutputWidth;
            outputHeight = interpreter->mGameOutputHeight;
        }
    }
#endif

    if (Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(CVAR_LOW_RES_MODE, 0) ==
        1) { // N64 Mode takes priority
        const float sw = size.y * 320.0f / 240.0f;
        pos = ImVec2(floor(size.x / 2 - sw / 2), 0);
        size = ImVec2(sw, size.y);
    } else if (Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(
                   CVAR_PREFIX_ADVANCED_RESOLUTION ".Enabled", 0)) {
        if (!Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(
                CVAR_PREFIX_ADVANCED_RESOLUTION ".PixelPerfectMode", 0)) {
            if (!Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(
                    CVAR_PREFIX_ADVANCED_RESOLUTION ".IgnoreAspectCorrection", 0)) {
                float sWdth = size.y * interpreter->mCurDimensions.width / interpreter->mCurDimensions.height;
                float sHght = size.x * interpreter->mCurDimensions.height / interpreter->mCurDimensions.width;

                float sPosX = floor(size.x / 2.0f - sWdth / 2.0f);
                float sPosY = floor(size.y / 2.0f - sHght / 2.0f);
                if (sPosY < 0.0f) { // pillarbox
                    sPosY = 0.0f;   // clamp y position
                    sHght = size.y; // reset height
                }
                if (sPosX < 0.0f) { // letterbox
                    sPosX = 0.0f;   // clamp x position
                    sWdth = size.x; // reset width
                }
                pos = ImVec2(sPosX, sPosY);
                size = ImVec2(sWdth, sHght);
            }
        } else { // in pixel perfect mode it's much easier
            const int factor = GetIntegerScaleFactor(outputWidth, outputHeight);
            float sPosX = floor(size.x / 2.0f - (outputWidth * factor) / 2.0f);
            float sPosY = floor(size.y / 2.0f - (outputHeight * factor) / 2.0f);
            pos = ImVec2(sPosX, sPosY);
            size = ImVec2(float(outputWidth) * factor,
                          float(outputHeight) * factor);
        }
    }
    if (fb) {
        ImGui::SetCursorPos(pos);
#ifdef ENABLE_DX11
        if (mImpl.Backend == WindowBackend::FAST3D_DXGI_DX11 && mGameScaling) {
            auto cvars = Ship::Context::GetRawInstance()->GetConsoleVariables();
            mGameScaling->sharpness = static_cast<float>(std::clamp(
                cvars->GetInteger(CVAR_PREFIX_ADVANCED_RESOLUTION ".OutputSharpness", 4), 1, 10));
            auto* drawList = ImGui::GetWindowDrawList();
            drawList->AddCallback([](const ImDrawList*, const ImDrawCmd* cmd) {
                const auto* gui = static_cast<const Fast3dGui*>(cmd->UserCallbackData);
                auto& scaling = *gui->mGameScaling;
                auto* context = static_cast<ID3D11DeviceContext*>(gui->mImpl.Dx11.DeviceContext);
                if (scaling.uploadedSharpness != scaling.sharpness) {
                    const float parameters[4] = {scaling.sharpness};
                    context->UpdateSubresource(scaling.parameters.Get(), 0, nullptr, parameters, 0, 0);
                    scaling.uploadedSharpness = scaling.sharpness;
                }
                // Fast3D owns slots 0 through 2. The output pass uses the last slot.
                context->PSSetConstantBuffers(13, 1, scaling.parameters.GetAddressOf());
                context->PSSetSamplers(0, 1, scaling.sampler.GetAddressOf());
                context->PSSetShader(scaling.shader.Get(), nullptr, 0);
            }, this);
            ImGui::Image(reinterpret_cast<ImTextureID>(fb), size);
            drawList->AddCallback([](const ImDrawList*, const ImDrawCmd* cmd) {
                const auto* gui = static_cast<const Fast3dGui*>(cmd->UserCallbackData);
                auto* context = static_cast<ID3D11DeviceContext*>(gui->mImpl.Dx11.DeviceContext);
                ID3D11Buffer* buffer = nullptr;
                context->PSSetConstantBuffers(13, 1, &buffer);
            }, this);
            drawList->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
        } else
#endif
        {
            ImGui::Image(reinterpret_cast<ImTextureID>(fb), size);
        }
    }

    ImGui::End();
}

void Fast3dGui::ApplyResolutionChanges() {
    ImVec2 size = ImGui::GetContentRegionAvail();

    const float aspectRatioX = Ship::Context::GetRawInstance()->GetConsoleVariables()->GetFloat(
        CVAR_PREFIX_ADVANCED_RESOLUTION ".AspectRatioX", 16.0f);
    const float aspectRatioY = Ship::Context::GetRawInstance()->GetConsoleVariables()->GetFloat(
        CVAR_PREFIX_ADVANCED_RESOLUTION ".AspectRatioY", 9.0f);
    const uint32_t verticalPixelCount = Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(
        CVAR_PREFIX_ADVANCED_RESOLUTION ".VerticalPixelCount", 480);
    const bool verticalResolutionToggle = Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(
        CVAR_PREFIX_ADVANCED_RESOLUTION ".VerticalResolutionToggle", 0);

    const bool aspectRatioIsEnabled = (aspectRatioX > 0.0f) && (aspectRatioY > 0.0f);

    constexpr uint32_t minResolutionWidth = 320;
    constexpr uint32_t minResolutionHeight = 240;
    constexpr uint32_t maxResolutionWidth = 8096;  // the renderer's actual limit is 16384
    constexpr uint32_t maxResolutionHeight = 4320; // on either axis. if you have the VRAM for it.
    uint32_t newWidth;
    uint32_t newHeight;
    const auto interpreter = mInterpreter.lock().get();
    interpreter->GetCurDimensions(&newWidth, &newHeight);

    if (verticalResolutionToggle) { // Use fixed vertical resolution
        if (aspectRatioIsEnabled) {
            newWidth = uint32_t(float(verticalPixelCount / aspectRatioY) * aspectRatioX);
        } else {
            newWidth = uint32_t(float(verticalPixelCount * size.x / size.y));
        }
        newHeight = verticalPixelCount;
    } else { // Use the window's resolution
        if (aspectRatioIsEnabled) {
            if (((float)interpreter->mGameWindowViewport.height / interpreter->mGameWindowViewport.width) <
                (aspectRatioY / aspectRatioX)) {
                // when pillarboxed
                newWidth = uint32_t(float(interpreter->mCurDimensions.height / aspectRatioY) * aspectRatioX);
            } else { // when letterboxed
                newHeight = uint32_t(float(interpreter->mCurDimensions.width / aspectRatioX) * aspectRatioY);
            }
        } // else, having both options turned off does nothing.
    }
    // clamp values to prevent renderer crash
    if (newWidth < minResolutionWidth) {
        newWidth = minResolutionWidth;
    }
    if (newHeight < minResolutionHeight) {
        newHeight = minResolutionHeight;
    }
    if (newWidth > maxResolutionWidth) {
        newWidth = maxResolutionWidth;
    }
    if (newHeight > maxResolutionHeight) {
        newHeight = maxResolutionHeight;
    }
    // apply new dimensions
    interpreter->mCurDimensions.width = newWidth;
    interpreter->mCurDimensions.height = newHeight;
    // centring the image is done in Fast3dGui::DrawGame().
}

int16_t Fast3dGui::GetIntegerScaleFactor(uint32_t width, uint32_t height) {
    const auto interpreter = mInterpreter.lock().get();
    if (!Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(
            CVAR_PREFIX_ADVANCED_RESOLUTION ".IntegerScale.FitAutomatically", 0)) {
        int16_t factor = Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(
            CVAR_PREFIX_ADVANCED_RESOLUTION ".IntegerScale.Factor", 1);

        if (Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(
                CVAR_PREFIX_ADVANCED_RESOLUTION ".IntegerScale.NeverExceedBounds", 1)) {
            if (((float)interpreter->mGameWindowViewport.height / interpreter->mGameWindowViewport.width) <
                ((float)height / width)) {
                if ((uint32_t)factor > interpreter->mGameWindowViewport.height / height) {
                    factor = interpreter->mGameWindowViewport.height / height;
                }
            } else {
                if ((uint32_t)factor > interpreter->mGameWindowViewport.width / width) {
                    factor = interpreter->mGameWindowViewport.width / width;
                }
            }
        }

        if (factor < 1) {
            factor = 1;
        }
        return factor;
    } else {
        int16_t factor = 1;

        if (((float)interpreter->mGameWindowViewport.height / interpreter->mGameWindowViewport.width) <
            ((float)height / width)) {
            factor = interpreter->mGameWindowViewport.height / height;
        } else {
            factor = interpreter->mGameWindowViewport.width / width;
        }

        factor += Ship::Context::GetRawInstance()->GetConsoleVariables()->GetInteger(
            CVAR_PREFIX_ADVANCED_RESOLUTION ".IntegerScale.ExceedBoundsBy", 0);

        if (factor < 1) {
            factor = 1;
        }
        return factor;
    }
}

ImTextureID Fast3dGui::GetTextureById(int32_t id) {
    GfxRenderingAPI* api = mInterpreter.lock()->GetCurrentRenderingAPI();
    return api->GetTextureById(id);
}

bool Fast3dGui::HasTextureByName(const std::string& name) {
    return mGuiTextures.contains(name);
}

ImTextureID Fast3dGui::GetTextureByName(const std::string& name) {
    if (!HasTextureByName(name)) {
        return nullptr;
    }
    return GetTextureById(mGuiTextures[name].RendererTextureId);
}

ImVec2 Fast3dGui::GetTextureSize(const std::string& name) {
    if (!HasTextureByName(name)) {
        return ImVec2(0, 0);
    }
    return ImVec2(mGuiTextures[name].Width, mGuiTextures[name].Height);
}

void Fast3dGui::LoadTextureFromRawImage(const std::string& name, const std::string& path) {
    auto initData = std::make_shared<Ship::ResourceInitData>();
    initData->Format = RESOURCE_FORMAT_BINARY;
    initData->Type = static_cast<uint32_t>(RESOURCE_TYPE_GUI_TEXTURE);
    initData->ResourceVersion = 0;
    initData->Path = path;
    auto guiTexture = std::static_pointer_cast<Ship::GuiTexture>(
        Ship::Context::GetRawInstance()->GetResourceManager()->LoadResource(path, false, initData));

    LoadTextureFromResource(name, guiTexture);
}

void Fast3dGui::LoadTextureFromResource(const std::string& name, std::shared_ptr<Ship::GuiTexture> texture) {
    GfxRenderingAPI* api = mInterpreter.lock()->GetCurrentRenderingAPI();

    // TODO: Nothing ever unloads the texture from Fast3D here.
    texture->Metadata.RendererTextureId = api->NewTexture();
    api->SelectTexture(0, texture->Metadata.RendererTextureId);
    api->SetSamplerParameters(0, false, 0, 0);
    api->UploadTexture(texture->Data, texture->Metadata.Width, texture->Metadata.Height);

    mGuiTextures[name] = texture->Metadata;
}

void Fast3dGui::LoadGuiTexture(const std::string& name, const Fast::Texture& res, const std::string& palettePath,
                               const ImVec4& tint) {
    GfxRenderingAPI* api = mInterpreter.lock()->GetCurrentRenderingAPI();
    std::vector<uint8_t> texBuffer;
    texBuffer.reserve(res.Width * res.Height * 4);

    // For HD textures we need to load the buffer raw (similar to inside gfx_pp)
    if ((res.Flags & TEX_FLAG_LOAD_AS_RAW) != 0) {
        // Raw loading doesn't support TLUT textures
        if (res.Type == Fast::TextureType::Palette8bpp) {
            // TODO convert other image types
            SPDLOG_WARN("ImGui::ResourceLoad: Attempting to load unsupported image type");
            return;
        }

        texBuffer.assign(res.ImageData, res.ImageData + (res.Width * res.Height * 4));
    } else {
        switch (res.Type) {
            case Fast::TextureType::RGBA32bpp:
                texBuffer.assign(res.ImageData, res.ImageData + (res.Width * res.Height * 4));
                break;
            case Fast::TextureType::RGBA16bpp: {
                for (int32_t i = 0; i < res.Width * res.Height; i++) {
                    uint8_t b1 = res.ImageData[i * 2 + 0];
                    uint8_t b2 = res.ImageData[i * 2 + 1];
                    uint8_t r = (b1 >> 3) * 0xFF / 0x1F;
                    uint8_t g = (((b1 & 7) << 2) | (b2 >> 6)) * 0xFF / 0x1F;
                    uint8_t b = ((b2 >> 1) & 0x1F) * 0xFF / 0x1F;
                    uint8_t a = 0xFF * (b2 & 1);
                    texBuffer.push_back(r);
                    texBuffer.push_back(g);
                    texBuffer.push_back(b);
                    texBuffer.push_back(a);
                }
                break;
            }
            case Fast::TextureType::Palette4bpp: {
                if (palettePath.empty()) {
                    SPDLOG_WARN("ImGui::ResourceLoad: Palette4bpp requires a palette path for asset: {}", name);
                    return;
                }

                auto paletteRes = std::static_pointer_cast<Fast::Texture>(
                    Ship::Context::GetRawInstance()->GetResourceManager()->LoadResource(palettePath));

                if (!paletteRes || !paletteRes->ImageData) {
                    SPDLOG_WARN("ImGui::ResourceLoad: Failed to load palette asset from path: {}", palettePath);
                    return;
                }

                for (int32_t i = 0; i < res.Width * res.Height; i += 2) {
                    uint8_t b = res.ImageData[i / 2];

                    uint8_t idx1 = b >> 4;
                    uint8_t p1_b1 = paletteRes->ImageData[idx1 * 2 + 0];
                    uint8_t p1_b2 = paletteRes->ImageData[idx1 * 2 + 1];
                    uint8_t r1 = (p1_b1 >> 3) * 0xFF / 0x1F;
                    uint8_t g1 = (((p1_b1 & 7) << 2) | (p1_b2 >> 6)) * 0xFF / 0x1F;
                    uint8_t b1 = ((p1_b2 >> 1) & 0x1F) * 0xFF / 0x1F;
                    uint8_t a1 = 0xFF * (p1_b2 & 1);
                    texBuffer.push_back(r1);
                    texBuffer.push_back(g1);
                    texBuffer.push_back(b1);
                    texBuffer.push_back(a1);

                    uint8_t idx2 = b & 0xF;
                    uint8_t p2_b1 = paletteRes->ImageData[idx2 * 2 + 0];
                    uint8_t p2_b2 = paletteRes->ImageData[idx2 * 2 + 1];
                    uint8_t r2 = (p2_b1 >> 3) * 0xFF / 0x1F;
                    uint8_t g2 = (((p2_b1 & 7) << 2) | (p2_b2 >> 6)) * 0xFF / 0x1F;
                    uint8_t b2 = ((p2_b2 >> 1) & 0x1F) * 0xFF / 0x1F;
                    uint8_t a2 = 0xFF * (p2_b2 & 1);
                    texBuffer.push_back(r2);
                    texBuffer.push_back(g2);
                    texBuffer.push_back(b2);
                    texBuffer.push_back(a2);
                }
                break;
            }
            case Fast::TextureType::GrayscaleAlpha16bpp: {
                for (int32_t i = 0; i < res.Width * res.Height; i++) {
                    uint8_t color = res.ImageData[i * 2 + 0];
                    uint8_t alpha = res.ImageData[i * 2 + 1];
                    texBuffer.push_back(color);
                    texBuffer.push_back(color);
                    texBuffer.push_back(color);
                    texBuffer.push_back(alpha);
                }
                break;
            }
            case Fast::TextureType::GrayscaleAlpha8bpp: {
                for (int32_t i = 0; i < res.Width * res.Height; i++) {
                    uint8_t ia = res.ImageData[i];
                    uint8_t color = ((ia >> 4) & 0xF) * 255 / 15;
                    uint8_t alpha = (ia & 0xF) * 255 / 15;
                    texBuffer.push_back(color);
                    texBuffer.push_back(color);
                    texBuffer.push_back(color);
                    texBuffer.push_back(alpha);
                }
                break;
            }
            case Fast::TextureType::GrayscaleAlpha4bpp: {
                for (int32_t i = 0; i < res.Width * res.Height; i += 2) {
                    uint8_t b = res.ImageData[i / 2];

                    uint8_t ia4 = b >> 4;
                    uint8_t color = ((ia4 >> 1) & 0xF) * 255 / 0b111;
                    uint8_t alpha = (ia4 & 1) * 255;
                    texBuffer.push_back(color);
                    texBuffer.push_back(color);
                    texBuffer.push_back(color);
                    texBuffer.push_back(alpha);

                    ia4 = b & 0xF;
                    color = ((ia4 >> 1) & 0xF) * 255 / 0b111;
                    alpha = (ia4 & 1) * 255;
                    texBuffer.push_back(color);
                    texBuffer.push_back(color);
                    texBuffer.push_back(color);
                    texBuffer.push_back(alpha);
                }
                break;
            }
            case Fast::TextureType::Grayscale8bpp: {
                for (int32_t i = 0; i < res.Width * res.Height; i++) {
                    uint8_t ia = res.ImageData[i];
                    texBuffer.push_back(ia);
                    texBuffer.push_back(ia);
                    texBuffer.push_back(ia);
                    texBuffer.push_back(ia);
                }
                break;
            }
            case Fast::TextureType::Grayscale4bpp: {
                for (int32_t i = 0; i < res.Width * res.Height; i += 2) {
                    uint8_t b = res.ImageData[i / 2];

                    uint8_t ia4 = ((b >> 4) * 0xFF) / 0b1111;
                    texBuffer.push_back(ia4);
                    texBuffer.push_back(ia4);
                    texBuffer.push_back(ia4);
                    texBuffer.push_back(ia4);

                    ia4 = ((b & 0xF) * 0xFF) / 0b1111;
                    texBuffer.push_back(ia4);
                    texBuffer.push_back(ia4);
                    texBuffer.push_back(ia4);
                    texBuffer.push_back(ia4);
                }
                break;
            }
            default:
                // TODO convert other image types
                SPDLOG_WARN("ImGui::ResourceLoad: Attempting to load unsupported image type");
                return;
        }
    }

    for (size_t pixel = 0; pixel < texBuffer.size() / 4; pixel++) {
        texBuffer[pixel * 4 + 0] *= tint.x;
        texBuffer[pixel * 4 + 1] *= tint.y;
        texBuffer[pixel * 4 + 2] *= tint.z;
        texBuffer[pixel * 4 + 3] *= tint.w;
    }

    Ship::GuiTextureMetadata asset;
    asset.RendererTextureId = api->NewTexture();
    asset.Width = res.Width;
    asset.Height = res.Height;

    api->SelectTexture(0, asset.RendererTextureId);
    api->SetSamplerParameters(0, false, 0, 0);
    api->UploadTexture(texBuffer.data(), res.Width, res.Height);

    mGuiTextures[name] = asset;
}

void Fast3dGui::LoadGuiTexture(const std::string& name, const std::string& path, const std::string& palettePath,
                               const ImVec4& tint) {
    const auto res = static_cast<Fast::Texture*>(
        Ship::Context::GetRawInstance()->GetResourceManager()->LoadResource(path, true).get());

    LoadGuiTexture(name, *res, palettePath, tint);
}

void Fast3dGui::UnloadTexture(const std::string& name) {
    if (mGuiTextures.contains(name)) {
        Ship::GuiTextureMetadata tex = mGuiTextures[name];
        GfxRenderingAPI* api = mInterpreter.lock()->GetCurrentRenderingAPI();
        api->DeleteTexture(tex.RendererTextureId);
        mGuiTextures.erase(name);
    }
}

} // namespace Fast
