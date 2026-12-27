#pragma once
// Test builds only. Runs the whole game slower than real time while footage is
// captured, so that every frame can be drawn completely on an exact time step.
#ifdef AMALUR_TEST_HOOKS
#include <Windows.h>
#include <dxgi.h>
#include <atomic>
#include <cstdlib>
#include "core/Logger.h"
#include "MinHook.h"
namespace TestClock
{
    using CounterFn = BOOL(WINAPI*)(LARGE_INTEGER*);
    inline CounterFn RealCounter = &QueryPerformanceCounter;
    struct Scale { double Real, Virtual, Slow; };
    inline Scale Scales[2]{ { 0, 0, 1 }, { 0, 0, 1 } };
    inline std::atomic<unsigned> Active{ 0 };
    inline double PerSecond = 0, TickBase = 0; // counts per second; milliseconds at start
    inline double Real() { LARGE_INTEGER now{}; RealCounter(&now); return static_cast<double>(now.QuadPart); }
    inline double Counts(double real) { const auto scale = Scales[Active.load(std::memory_order_acquire)]; return scale.Virtual + (real - scale.Real) / scale.Slow; }
    inline double Seconds() { return Counts(Real()) / PerSecond; }
    inline double Slow() { return Scales[Active.load()].Slow; }
    inline std::atomic<unsigned> Steps{ 0 }; // passes of the game's main loop
    inline void Set(double slow)
    {
        if (!PerSecond || slow < 1 || slow > 100) return;
        const auto next = Active.load() ^ 1; const double real = Real();
        Scales[next] = { real, Counts(real), slow }; Active.store(next, std::memory_order_release);
        Logger::WriteFormat(Logger::Level::Info, "SCENARIO CLOCK slow=%.2f", slow);
    }
    inline BOOL WINAPI Counter(LARGE_INTEGER* out) { out->QuadPart = static_cast<LONGLONG>(Counts(Real())); return TRUE; }
    inline ULONGLONG WINAPI Ticks64() { return static_cast<ULONGLONG>(TickBase + Seconds() * 1000); }
    inline DWORD WINAPI Ticks() { return static_cast<DWORD>(Ticks64()); }

    using ModesFn = HRESULT(WINAPI*)(IDXGIOutput*, DXGI_FORMAT, UINT, UINT*, DXGI_MODE_DESC*);
    inline ModesFn RealModes = nullptr;
    // Offers one extra mode, so the game can draw larger than the monitor.
    inline HRESULT WINAPI Modes(IDXGIOutput* output, DXGI_FORMAT format, UINT flags, UINT* count, DXGI_MODE_DESC* list)
    {
        if (!count) return RealModes(output, format, flags, count, list);
        UINT real = 0; HRESULT hr = RealModes(output, format, flags, &real, nullptr);
        if (FAILED(hr) || !real) return hr;
        if (!list) { *count = real + 1; return hr; }
        if (*count < real + 1) return DXGI_ERROR_MORE_DATA;
        hr = RealModes(output, format, flags, &real, list); if (FAILED(hr)) return hr;
        list[real] = list[real - 1]; list[real].Width = 3840; list[real].Height = 2160; list[real].RefreshRate = { 60, 1 };
        *count = real + 1; return hr;
    }
    inline void Hook(void* target, void* detour, void** original)
    { if (target && MH_CreateHook(target, detour, original) == MH_OK) MH_EnableHook(target); else Logger::Write(Logger::Level::Warning, "SCENARIO CLOCK hook failed"); }
    // A window never grows past the monitor, so the picture's own size is set here.
    inline std::atomic<unsigned> WantWidth{ 0 }, WantHeight{ 0 };
    using ResizeFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
    using RectFn = BOOL(WINAPI*)(HWND, RECT*);
    using TargetFn = HRESULT(WINAPI*)(IDXGISwapChain*, const DXGI_MODE_DESC*);
    inline ResizeFn RealResize = nullptr; inline RectFn RealRect = nullptr; inline TargetFn RealTarget = nullptr;
    inline HRESULT WINAPI Resize(IDXGISwapChain* chain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
    {
        const auto w = WantWidth.load(), h = WantHeight.load();
        const auto hr = RealResize(chain, count, w ? w : width, h ? h : height, format, flags);
        Logger::WriteFormat(Logger::Level::Info, "SCENARIO SIZE buffers asked %ux%u want %ux%u hr=%08X", width, height, w, h, hr); return hr;
    }
    inline HRESULT WINAPI Target(IDXGISwapChain* chain, const DXGI_MODE_DESC* mode)
    {
        const auto hr = RealTarget(chain, mode);
        Logger::WriteFormat(Logger::Level::Info, "SCENARIO SIZE target %ux%u hr=%08X", mode ? mode->Width : 0, mode ? mode->Height : 0, hr); return hr;
    }
    inline BOOL WINAPI ClientRect(HWND window, RECT* rect)
    {
        const BOOL ok = RealRect(window, rect);
        if (ok && WantWidth && rect->right > 1000) { rect->right = static_cast<LONG>(WantWidth); rect->bottom = static_cast<LONG>(WantHeight); }
        return ok;
    }
    inline void Chain(IDXGISwapChain* chain)
    {
        static bool done = false; if (done) return; done = true; void** table = *reinterpret_cast<void***>(chain);
        Hook(table[13], reinterpret_cast<void*>(&Resize), reinterpret_cast<void**>(&RealResize));
        Hook(table[14], reinterpret_cast<void*>(&Target), reinterpret_cast<void**>(&RealTarget));
        Hook(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetClientRect")), reinterpret_cast<void*>(&ClientRect), reinterpret_cast<void**>(&RealRect));
    }
    inline void Install()
    {
        if (!GetEnvironmentVariableA("AMALURCOOP_TEST_DIR", nullptr, 0)) return;
        const auto kernel = GetModuleHandleW(L"kernel32.dll"); LARGE_INTEGER rate{}; QueryPerformanceFrequency(&rate);
        const auto ticks = static_cast<double>(GetTickCount64()); const auto counter = GetProcAddress(kernel, "QueryPerformanceCounter");
        void* original = nullptr;
        if (MH_CreateHook(reinterpret_cast<void*>(counter), reinterpret_cast<void*>(&Counter), &original) != MH_OK) return;
        RealCounter = reinterpret_cast<CounterFn>(original);
        const double real = Real(); Scales[0] = Scales[1] = { real, real, 1 };
        PerSecond = static_cast<double>(rate.QuadPart); TickBase = ticks - real / PerSecond * 1000;
        MH_EnableHook(reinterpret_cast<void*>(counter));
        void* unused = nullptr;
        Hook(reinterpret_cast<void*>(GetProcAddress(kernel, "GetTickCount64")), reinterpret_cast<void*>(&Ticks64), &unused);
        Hook(reinterpret_cast<void*>(GetProcAddress(kernel, "GetTickCount")), reinterpret_cast<void*>(&Ticks), &unused);
        IDXGIFactory* factory = nullptr; IDXGIAdapter* adapter = nullptr; IDXGIOutput* output = nullptr;
        if (SUCCEEDED(CreateDXGIFactory(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory))))
        {
            for (UINT a = 0; !output && SUCCEEDED(factory->EnumAdapters(a, &adapter)); ++a) { adapter->EnumOutputs(0, &output); adapter->Release(); }
            if (output) { Hook((*reinterpret_cast<void***>(output))[8], reinterpret_cast<void*>(&Modes), reinterpret_cast<void**>(&RealModes)); output->Release(); }
            factory->Release();
        }
        Logger::WriteFormat(Logger::Level::Info, "SCENARIO CLOCK installed modes=%u", RealModes ? 1u : 0u);
    }
}
#endif
