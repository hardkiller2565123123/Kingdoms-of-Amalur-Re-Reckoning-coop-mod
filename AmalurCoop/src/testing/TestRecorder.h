#pragma once
// Test builds only: "<console dir>\<role>.rec" holding "<output.mp4>|<seconds>|<speed>"
// records the game's own frames to H.264 with Media Foundation.
#ifdef AMALUR_TEST_HOOKS
#include <Windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "core/Logger.h"
#include "testing/TestClock.h"
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
namespace TestRecorder
{
    // Heavy per-actor test logs pause while footage is captured.
    inline std::atomic<bool> Recording{ false };
    struct Frame { LONGLONG Time; std::vector<std::uint8_t> Pixels; };
    struct Session
    {
        std::string File; UINT Width = 0, Height = 0; double Start = 0, Step = 0; LONGLONG Count = 0, Total = 0; unsigned Late = 0; bool Rgba = false;
        unsigned Taken = 0, Dropped = 0; bool Done = false;
        std::mutex Mutex; std::condition_variable Wake, Room; std::deque<Frame> Queue;
        ID3D11Texture2D* Ring[3]{}; LONGLONG Times[3]{ -1, -1, -1 }; unsigned Next = 0;
    };
    inline void Encode(Session* session)
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED); MFStartup(MF_VERSION);
        IMFSinkWriter* writer = nullptr; IMFMediaType *out = nullptr, *in = nullptr; IMFAttributes* options = nullptr; DWORD stream = 0;
        const std::wstring path(session->File.begin(), session->File.end());
        MFCreateAttributes(&options, 1); options->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        HRESULT hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, options, &writer);
        const auto common = [&](IMFMediaType* type) {
            type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeSize(type, MF_MT_FRAME_SIZE, session->Width, session->Height);
            MFSetAttributeRatio(type, MF_MT_FRAME_RATE, 60, 1); MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1); };
        if (SUCCEEDED(hr)) { MFCreateMediaType(&out); common(out); out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264); out->SetUINT32(MF_MT_AVG_BITRATE, session->Width > 1920 ? 110000000 : 45000000); hr = writer->AddStream(out, &stream); }
        if (SUCCEEDED(hr)) { MFCreateMediaType(&in); common(in); in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32); in->SetUINT32(MF_MT_DEFAULT_STRIDE, session->Width * 4); hr = writer->SetInputMediaType(stream, in, nullptr); }
        if (SUCCEEDED(hr)) hr = writer->BeginWriting();
        unsigned written = 0;
        for (;;)
        {
            Frame frame;
            {
                std::unique_lock<std::mutex> lock(session->Mutex);
                session->Wake.wait(lock, [&] { return session->Done || !session->Queue.empty(); });
                if (session->Queue.empty()) break;
                frame = std::move(session->Queue.front()); session->Queue.pop_front(); session->Room.notify_one();
            }
            if (FAILED(hr)) continue;
            if (session->Rgba) for (std::size_t i = 0; i < frame.Pixels.size(); i += 4) std::swap(frame.Pixels[i], frame.Pixels[i + 2]);
            IMFMediaBuffer* buffer = nullptr; IMFSample* sample = nullptr; BYTE* data = nullptr;
            const auto size = static_cast<DWORD>(frame.Pixels.size());
            MFCreateMemoryBuffer(size, &buffer); buffer->Lock(&data, nullptr, nullptr); std::memcpy(data, frame.Pixels.data(), size);
            buffer->Unlock(); buffer->SetCurrentLength(size);
            MFCreateSample(&sample); sample->AddBuffer(buffer); sample->SetSampleTime(frame.Time * 10000000 / 60); sample->SetSampleDuration(166667);
            hr = writer->WriteSample(stream, sample); if (SUCCEEDED(hr)) ++written;
            sample->Release(); buffer->Release();
        }
        const HRESULT end = writer ? writer->Finalize() : E_FAIL;
        Logger::WriteFormat(Logger::Level::Info, "SCENARIO RECORDED %ux%u frames=%u late=%u hr=%08X end=%08X", session->Width, session->Height, written, session->Late, hr, end);
        if (in) in->Release(); if (out) out->Release(); if (options) options->Release(); if (writer) writer->Release();
        std::ofstream(session->File + ".done") << written << " " << session->Late << " " << session->Width;
        delete session; MFShutdown(); CoUninitialize();
    }
    inline void Take(Session& session, ID3D11DeviceContext* context, unsigned slot)
    {
        if (session.Times[slot] < 0) return;
        D3D11_MAPPED_SUBRESOURCE map{};
        if (SUCCEEDED(context->Map(session.Ring[slot], 0, D3D11_MAP_READ, 0, &map)))
        {
            Frame frame; frame.Time = session.Times[slot]; frame.Pixels.resize(static_cast<std::size_t>(session.Width) * session.Height * 4);
            for (UINT y = 0; y < session.Height; ++y)
                std::memcpy(frame.Pixels.data() + static_cast<std::size_t>(y) * session.Width * 4, static_cast<std::uint8_t*>(map.pData) + y * map.RowPitch, session.Width * 4);
            context->Unmap(session.Ring[slot], 0);
            std::unique_lock<std::mutex> lock(session.Mutex);
            // 32-bit process: keep the backlog small and wait for the encoder.
            if (!session.Room.wait_for(lock, std::chrono::seconds(8), [&] { return session.Queue.size() < 3; }))
                Logger::WriteFormat(Logger::Level::Warning, "SCENARIO RECORDER encoder stalled at frame %u", session.Taken);
            session.Queue.push_back(std::move(frame)); ++session.Taken;
        }
        session.Times[slot] = -1; session.Wake.notify_one();
    }
    inline void Pump(IDXGISwapChain* swapChain)
    {
        static Session* session = nullptr; static std::string control;
        if (control.empty())
        {
            char directory[MAX_PATH]{}, role[16]{};
            if (!GetEnvironmentVariableA("AMALURCOOP_TEST_DIR", directory, MAX_PATH) || !GetEnvironmentVariableA("AMALURCOOP_AUTOTEST", role, 16)) return;
            control = std::string(directory) + "\\" + role + ".rec";
        }
        const auto now = GetTickCount64();
        // The renderer may draw one game step twice; that copy is no new frame.
        static unsigned step = 0; const auto steps = TestClock::Steps.load();
        if (session && steps == step) return;
        step = steps;
        if (!session)
        {
            static ULONGLONG nextLook = 0; if (now < nextLook) return; nextLook = now + 50;
            std::ifstream file(control); std::string line; if (!file || !std::getline(file, line)) return;
            file.close(); DeleteFileA(control.c_str());
            const auto bar = line.find('|'); if (bar == std::string::npos) return;
            const auto second = line.find('|', bar + 1); const double speed = second == std::string::npos ? 1 : std::atof(line.c_str() + second + 1);
            session = new Session; session->File = line.substr(0, bar);
            session->Step = speed / 60; session->Total = static_cast<LONGLONG>(std::atof(line.c_str() + bar + 1) / session->Step);
            session->Start = TestClock::Seconds(); Recording = true;
        }
        ID3D11Texture2D *back = nullptr, *resolved = nullptr; ID3D11Device* device = nullptr; ID3D11DeviceContext* context = nullptr;
        if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) return;
        back->GetDevice(&device); device->GetImmediateContext(&context);
        D3D11_TEXTURE2D_DESC desc{}; back->GetDesc(&desc);
        auto plain = desc; plain.SampleDesc = { 1, 0 }; plain.BindFlags = 0; plain.MiscFlags = 0;
        if (!session->Width)
        {
            session->Width = desc.Width; session->Height = desc.Height;
            session->Rgba = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
            auto staging = plain; staging.Usage = D3D11_USAGE_STAGING; staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            for (auto& texture : session->Ring) device->CreateTexture2D(&staging, nullptr, &texture);
            std::thread(Encode, session).detach();
        }
        const auto time = session->Count++;
        const bool finished = time >= session->Total || !session->Ring[2];
        if (!finished)
        {
            const auto slot = session->Next; session->Next = (slot + 1) % 3;
            Take(*session, context, slot); // written three frames ago, so no stall
            ID3D11Texture2D* source = back;
            if (desc.SampleDesc.Count > 1 && SUCCEEDED(device->CreateTexture2D(&plain, nullptr, &resolved)))
            { context->ResolveSubresource(resolved, 0, back, 0, desc.Format); source = resolved; }
            context->CopyResource(session->Ring[slot], source); session->Times[slot] = time;
        }
        if (finished)
        {
            for (unsigned i = 0; i < 3; ++i) if (session->Ring[(session->Next + i) % 3]) Take(*session, context, (session->Next + i) % 3);
            for (auto& texture : session->Ring) if (texture) { texture->Release(); texture = nullptr; }
            { std::lock_guard<std::mutex> lock(session->Mutex); session->Done = true; session->Wake.notify_one(); }
            Recording = false; session = nullptr; // the encoder thread owns and frees it
        }
        if (session)
        {
            // The next frame starts exactly one step after this one did.
            const double due = session->Start + session->Count * session->Step;
            if (TestClock::Seconds() > due) { ++session->Late; session->Start = TestClock::Seconds() - session->Count * session->Step; }
            else while (TestClock::Seconds() < due) Sleep((due - TestClock::Seconds()) * TestClock::Slow() > .003 ? 1 : 0);
        }
        if (resolved) resolved->Release(); back->Release(); context->Release(); device->Release();
    }
}
#endif
