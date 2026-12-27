#include "world/WorldActorSync.h"
#include "menu/SessionFeatures.h"
#include "world/QuestSync.h"
#include "menu/MainMenuMultiplayer.h"
#include "engine/GameFrameHook.h"
#include "engine/WindowFocusPolicy.h"
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include "core/Config.h"
#include "engine/EngineRuntime.h"
#include <cstring>
#include "engine/HookManager.h"
#include "testing/TestRecorder.h"
#include "core/Logger.h"
#include "MinHook.h"
#include "network/NetworkManager.h"
#include "player/PositionTracker.h"
#include "player/RemotePlayerManager.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <intrin.h>
#include <mutex>
#ifdef AMALUR_TEST_HOOKS
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#include <fstream>
#include <string>
#include <vector>
#endif
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
namespace
{
    using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
    PresentFn g_originalPresent = nullptr;
    using RenderTransformFn = void(__thiscall*)(void*, const void*);
    RenderTransformFn g_originalRenderTransform = nullptr;
    void* g_renderTransformTarget = nullptr;
    thread_local bool g_correctingPose = false;

    void __fastcall HookedRenderTransform(void* rendering, void*, const void* matrix)
    {
        if (!g_correctingPose)
        {
            g_correctingPose = true;
            auto authoritative = RemotePlayerManager::PrepareRenderMatrix(reinterpret_cast<uintptr_t>(rendering));
            if (!authoritative) authoritative = WorldActorSync::PrepareRenderMatrix(reinterpret_cast<uintptr_t>(rendering));
            g_correctingPose = false;
            if (authoritative) matrix = reinterpret_cast<const void*>(authoritative);
        }
        g_originalRenderTransform(rendering, matrix);
    }

    void* g_presentTarget = nullptr;
    std::atomic<bool> g_hookInstalled = false;
    HWND g_gameWindow = nullptr;
    WNDPROC g_originalWndProc = nullptr;
    std::recursive_mutex g_renderMutex;
    std::atomic<unsigned> g_keyboardMessages{0}, g_mouseMessages{0};

    LRESULT CALLBACK HookedWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        // Count delivery only; leave keyboard/mouse messages untouched. These
        // distinguish lost OS input from a stalled simulation in user logs.
        if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) ++g_keyboardMessages;
        if (message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN) ++g_mouseMessages;
        if (WindowFocusPolicy::IsAutomaticDeactivation(message, wParam))
        {
            ClipCursor(nullptr);
            return DefWindowProcW(window, message, wParam, lParam);
        }
        return g_originalWndProc ? CallWindowProcW(g_originalWndProc, window, message, wParam, lParam)
            : DefWindowProcW(window, message, wParam, lParam);
    }

    void AttachWindow(IDXGISwapChain* swapChain)
    {
        if (g_gameWindow && IsWindow(g_gameWindow)) return;
        DXGI_SWAP_CHAIN_DESC desc{};
        if (FAILED(swapChain->GetDesc(&desc)) || !IsWindow(desc.OutputWindow)) return;
        SetLastError(0);
        auto original = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(desc.OutputWindow,
            GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(HookedWndProc)));
        if (!original && GetLastError() != 0) return;
        g_originalWndProc = original;
        g_gameWindow = desc.OutputWindow;
    }

#ifdef AMALUR_TEST_HOOKS
    // "<console dir>\<role>.shot" -> "<role>.bmp" holding the current frame.
    void TestScreenshot(IDXGISwapChain* swapChain)
    {
        char directory[MAX_PATH]{}, role[16]{};
        if (!GetEnvironmentVariableA("AMALURCOOP_TEST_DIR", directory, MAX_PATH) || !GetEnvironmentVariableA("AMALURCOOP_AUTOTEST", role, 16)) return;
        const std::string base = std::string(directory) + "\\" + role;
        if (!DeleteFileA((base + ".shot").c_str())) return;
        ID3D11Texture2D *back = nullptr, *resolved = nullptr, *copy = nullptr; ID3D11Device* device = nullptr; ID3D11DeviceContext* context = nullptr;
        if (SUCCEEDED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))))
        {
            back->GetDevice(&device); device->GetImmediateContext(&context);
            D3D11_TEXTURE2D_DESC desc{}; back->GetDesc(&desc);
            auto plain = desc; plain.SampleDesc = {1, 0}; plain.BindFlags = 0; plain.MiscFlags = 0;
            ID3D11Texture2D* source = back;
            if (desc.SampleDesc.Count > 1 && SUCCEEDED(device->CreateTexture2D(&plain, nullptr, &resolved)))
            { context->ResolveSubresource(resolved, 0, back, 0, desc.Format); source = resolved; }
            plain.Usage = D3D11_USAGE_STAGING; plain.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            D3D11_MAPPED_SUBRESOURCE map{};
            if (SUCCEEDED(device->CreateTexture2D(&plain, nullptr, &copy)))
            {
                context->CopyResource(copy, source);
                if (SUCCEEDED(context->Map(copy, 0, D3D11_MAP_READ, 0, &map)))
                {
                    BITMAPFILEHEADER file{}; BITMAPINFOHEADER info{};
                    info.biSize = sizeof(info); info.biWidth = desc.Width; info.biHeight = -static_cast<LONG>(desc.Height); info.biPlanes = 1; info.biBitCount = 32;
                    file.bfType = 0x4D42; file.bfOffBits = sizeof(file) + sizeof(info); file.bfSize = file.bfOffBits + desc.Width * desc.Height * 4;
                    std::ofstream out(base + ".tmpbmp", std::ios::binary);
                    out.write(reinterpret_cast<char*>(&file), sizeof(file)); out.write(reinterpret_cast<char*>(&info), sizeof(info));
                    const bool rgba = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
                    std::vector<std::uint8_t> row(desc.Width * 4);
                    for (UINT y = 0; y < desc.Height; ++y)
                    {
                        std::memcpy(row.data(), static_cast<std::uint8_t*>(map.pData) + y * map.RowPitch, row.size());
                        if (rgba) for (UINT x = 0; x < desc.Width; ++x) std::swap(row[x * 4], row[x * 4 + 2]);
                        out.write(reinterpret_cast<char*>(row.data()), row.size());
                    }
                    out.close(); context->Unmap(copy, 0);
                    MoveFileExA((base + ".tmpbmp").c_str(), (base + ".bmp").c_str(), MOVEFILE_REPLACE_EXISTING);
                    Logger::WriteFormat(Logger::Level::Info, "SCENARIO SHOT %ux%u format=%d", desc.Width, desc.Height, desc.Format);
                }
            }
        }
        if (copy) copy->Release(); if (resolved) resolved->Release(); if (back) back->Release();
        if (context) context->Release(); if (device) device->Release();
    }
#endif

    // Work of one game frame. Creating actors, applying hits and equipping gear
    // run game scripts, and the script engine is not thread-safe: this belongs
    // on the thread that runs the simulation, never on the render thread.
    std::recursive_mutex g_frameMutex;
    std::atomic<bool> g_stopping = false;
    std::atomic<unsigned> g_measuredFrames{0};
    std::atomic<std::uint64_t> g_workMicros{0}, g_peakMicros{0}, g_stageMicros[4]{};

    void RunGameFrame()
    {
        std::lock_guard<std::recursive_mutex> lock(g_frameMutex);
        if (g_stopping.load()) return;
        static int loadingScreens = 0;
        if (!loadingScreens && (loadingScreens = EngineRuntime::GrowLoadingScreenPool()) != 0)
            Logger::Write(loadingScreens > 0 ? Logger::Level::Info : Logger::Level::Warning,
                loadingScreens > 0 ? "Loading screen handles raised from 2 to 64" : "Loading screen handles not raised; this game build looks different");
        using FrameClock = std::chrono::steady_clock;
        FrameClock::time_point at[5]; at[0] = FrameClock::now();
        PositionTracker::Update(); at[1] = FrameClock::now();
        NetworkManager::CaptureLocalSnapshot(); at[2] = FrameClock::now();
        RemotePlayerManager::Update(); at[3] = FrameClock::now();
        RemotePlayerManager::PumpGameThread();
        SessionFeatures::Pump();
        WorldActorSync::Pump();
        QuestSync::Pump();
        MainMenuMultiplayer::CapturePlayerLabels(); at[4] = FrameClock::now();
        const auto micros = [](auto from, auto to) { return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(to - from).count()); };
        for (unsigned stage = 0; stage < 4; ++stage) g_stageMicros[stage] += micros(at[stage], at[stage + 1]);
        const auto total = micros(at[0], at[4]);
        g_workMicros += total; ++g_measuredFrames;
        if (total > g_peakMicros.load()) g_peakMicros = total;
    }

    // A78E90 closes every main-loop pass (call at A69D37), after the
    // simulation step has finished. Two other callers are modal loops.
    using FrameEndFn = void(__thiscall*)(void*, int);
    FrameEndFn g_originalFrameEnd = nullptr;
    void* g_frameEndTarget = nullptr;
    void __fastcall HookedFrameEnd(void* self, void*, int argument)
    {
        if (reinterpret_cast<uintptr_t>(_ReturnAddress()) == EngineRuntime::RuntimeAddress(0x00A69D3C)) RunGameFrame();
        g_originalFrameEnd(self, argument);
#ifdef AMALUR_TEST_HOOKS
        ++TestClock::Steps;
#endif
    }

    HRESULT WINAPI HookedPresent(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags)
    {
        if (flags & DXGI_PRESENT_TEST)
            return g_originalPresent ? g_originalPresent(swapChain, syncInterval, flags) : S_OK;
        std::lock_guard<std::recursive_mutex> lock(g_renderMutex);
        AttachWindow(swapChain);
#ifdef AMALUR_TEST_HOOKS
        TestScreenshot(swapChain);
        TestClock::Chain(swapChain);
        TestRecorder::Pump(swapChain);
#endif
        using FrameClock = std::chrono::steady_clock;
        static auto lastFrame = FrameClock::now();
        const auto settings = Config::Get();
        const bool foreground = GetForegroundWindow() == g_gameWindow;
#ifdef AMALUR_TEST_HOOKS
        // Unseen test windows would otherwise film at the background rate.
        static bool fineTimer = false; const bool wantFine = TestRecorder::Recording;
        if (wantFine != fineTimer) { wantFine ? timeBeginPeriod(1) : timeEndPeriod(1); fineTimer = wantFine; }
        const int fpsLimit = TestRecorder::Recording || TestClock::Slow() > 1 ? 0 : settings.BackgroundFPS;
#else
        const int fpsLimit = foreground ? settings.ForegroundFPS : settings.BackgroundFPS;
#endif
        if (fpsLimit > 0)
        {
            const auto remaining = std::chrono::duration<double>(1.0 / fpsLimit) - (FrameClock::now() - lastFrame);
            const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count();
            if (waitMs > 0) Sleep(static_cast<DWORD>(waitMs));
        }
        lastFrame = FrameClock::now();
        if (!foreground) ClipCursor(nullptr);

        static auto lastReport = FrameClock::now();
        if (lastFrame - lastReport >= std::chrono::seconds(5))
        {
            const auto frames = g_measuredFrames.exchange(0);
            const double scale = 1000.0 * (std::max)(frames, 1u);
            Logger::WriteFormat(Logger::Level::Debug,
                "Mod frame work avg=%.3fms peak=%.3fms frames=%u focus=%s cap=%d",
                g_workMicros.exchange(0) / scale, g_peakMicros.exchange(0) / 1000.0, frames, foreground ? "foreground" : "background", fpsLimit);
            Logger::WriteFormat(Logger::Level::Debug,
                "Mod stage averages tracker=%.3fms snapshot=%.3fms remote=%.3fms spawn/visual/motion=%.3fms",
                g_stageMicros[0].exchange(0) / scale, g_stageMicros[1].exchange(0) / scale, g_stageMicros[2].exchange(0) / scale, g_stageMicros[3].exchange(0) / scale);
            Logger::WriteFormat(Logger::Level::Debug,
                "Input delivery keys=%u clicks=%u windowEnabled=%u foreground=%u",
                g_keyboardMessages.exchange(0), g_mouseMessages.exchange(0),
                IsWindowEnabled(g_gameWindow) ? 1u : 0u, foreground ? 1u : 0u);
            lastReport = lastFrame;
        }
        return g_originalPresent ? g_originalPresent(swapChain, syncInterval, flags) : S_OK;
    }

    bool GetD3D11Methods(void*& present)
    {
        const wchar_t* className = L"AmalurCoopD3D11Probe";
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = className;
        RegisterClassExW(&wc);

        HWND window = CreateWindowExW(0, className, L"", WS_OVERLAPPEDWINDOW,
            0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
        if (!window)
        {
            UnregisterClassW(className, wc.hInstance);
            return false;
        }

        DXGI_SWAP_CHAIN_DESC desc{};
        desc.BufferCount = 1;
        desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.OutputWindow = window;
        desc.SampleDesc.Count = 1;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        IDXGISwapChain* swapChain = nullptr;
        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* context = nullptr;
        D3D_FEATURE_LEVEL featureLevel{};
        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0
        };

        HRESULT hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            levels, static_cast<UINT>(_countof(levels)), D3D11_SDK_VERSION,
            &desc, &swapChain, &device, &featureLevel, &context);

        if (FAILED(hr))
        {
            hr = D3D11CreateDeviceAndSwapChain(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                levels, static_cast<UINT>(_countof(levels)), D3D11_SDK_VERSION,
                &desc, &swapChain, &device, &featureLevel, &context);
        }

        if (SUCCEEDED(hr) && swapChain)
        {
            void** table = *reinterpret_cast<void***>(swapChain);
            present = table[8];
        }

        if (context) context->Release();
        if (device) device->Release();
        if (swapChain) swapChain->Release();
        DestroyWindow(window);
        UnregisterClassW(className, wc.hInstance);
        return present != nullptr;
    }

}
namespace GameFrameHook
{
    bool Initialize()
    {
        if (g_hookInstalled.load()) return true;
        void* target = nullptr;
        if (!HookManager::IsReady() || !GetD3D11Methods(target)) return false;
#ifdef AMALUR_TEST_HOOKS
        TestClock::Install();
#endif
        if (MH_CreateHook(target, reinterpret_cast<void*>(&HookedPresent),
            reinterpret_cast<void**>(&g_originalPresent)) != MH_OK) return false;
        if (MH_EnableHook(target) != MH_OK)
        {
            MH_RemoveHook(target);
            g_originalPresent = nullptr;
            return false;
        }
        g_presentTarget = target;
        const auto renderTarget = EngineRuntime::RuntimeAddress(0x00F116B0);
        const unsigned char expected[]{ 0x81, 0xEC, 0x84, 0, 0, 0 };
        unsigned char actual[sizeof(expected)]{};
        if (EngineRuntime::ReadBytes(renderTarget, actual, sizeof(actual)) &&
            !std::memcmp(actual, expected, sizeof(actual)) &&
            MH_CreateHook(reinterpret_cast<void*>(renderTarget), reinterpret_cast<void*>(&HookedRenderTransform),
                reinterpret_cast<void**>(&g_originalRenderTransform)) == MH_OK)
        {
            if (MH_EnableHook(reinterpret_cast<void*>(renderTarget)) == MH_OK)
            {
                g_renderTransformTarget = reinterpret_cast<void*>(renderTarget);
                Logger::Write("Native remote pose correction installed before render transform publication");
            }
            else MH_RemoveHook(reinterpret_cast<void*>(renderTarget));
        }
        if (!g_renderTransformTarget)
            Logger::Write(Logger::Level::Error, "Native remote pose correction unavailable; Present fallback only");
        const auto frameEnd = EngineRuntime::RuntimeAddress(0x00A78E90);
        const unsigned char frameEndCode[]{ 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x83, 0xEC, 0x54 };
        unsigned char frameEndActual[sizeof(frameEndCode)]{};
        if (!EngineRuntime::ReadBytes(frameEnd, frameEndActual, sizeof(frameEndActual)) ||
            std::memcmp(frameEndActual, frameEndCode, sizeof(frameEndCode)) ||
            MH_CreateHook(reinterpret_cast<void*>(frameEnd), reinterpret_cast<void*>(&HookedFrameEnd),
                reinterpret_cast<void**>(&g_originalFrameEnd)) != MH_OK ||
            MH_EnableHook(reinterpret_cast<void*>(frameEnd)) != MH_OK)
            Logger::Write(Logger::Level::Error, "Main loop hook unavailable; multiplayer cannot run in this game version");
        else
        {
            g_stopping = false;
            g_frameEndTarget = reinterpret_cast<void*>(frameEnd);
            Logger::Write("Main loop hook installed");
        }
        g_hookInstalled.store(true);
        Logger::Write("D3D11 game frame hook installed");
        return true;
    }
    void Shutdown()
    {
        if (g_renderTransformTarget) MH_DisableHook(g_renderTransformTarget);
        g_stopping = true;
        if (g_frameEndTarget) MH_DisableHook(g_frameEndTarget);
        if (g_presentTarget) MH_DisableHook(g_presentTarget);
        std::lock_guard<std::recursive_mutex> frameLock(g_frameMutex);
        std::lock_guard<std::recursive_mutex> lock(g_renderMutex);
        g_frameEndTarget = nullptr;
        if (IsWindow(g_gameWindow) && g_originalWndProc &&
            GetWindowLongPtrW(g_gameWindow, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(HookedWndProc))
            SetWindowLongPtrW(g_gameWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_originalWndProc));
        if (g_renderTransformTarget) MH_RemoveHook(g_renderTransformTarget);
        g_renderTransformTarget = nullptr;
        g_originalRenderTransform = nullptr;
        if (g_presentTarget) MH_RemoveHook(g_presentTarget);
        g_presentTarget = nullptr;
        g_originalPresent = nullptr;
        g_gameWindow = nullptr;
        g_originalWndProc = nullptr;
        g_hookInstalled.store(false);
    }
}
