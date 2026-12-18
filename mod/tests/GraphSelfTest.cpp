#include "audio_v2/AudioCoreRuntime.h"
#include "audio_v2/DlnaStreamServer.h"
#include <cstdio>

using namespace ammod::audio_v2;

namespace {
constexpr ApplePcmFormatView pcm{kAppleLinearPcm, 0x29, 4, 1, 4, 2, 32, 44100};
constexpr ApplePcmFormatView alac{0x616C6163, 0, 0, 4096, 0, 2, 0, 44100};
int parent, child, client, decoder, probe, nextDecoder;
enum class Order { Legacy, Late, BeforeStart, Stopped, Uninitialized, NativeStopped,
                   SplitCookie, LegacyRaat, Disposed, SeekRetry };

bool DisconnectedPull() {
    constexpr auto capacity = 1024u * 1024u;
    PcmFormat format{44100, 2, 24, 24, PcmEncoding::SignedInteger, true, 24};
    DlnaStreamSession session(L"test", format, DlnaStreamShape::FlacFile, capacity, {}, 4 * capacity);
    std::vector<BYTE> data(capacity);
    if (!session.Append(data.data(), capacity, false)) return false;
    {
        bool reachable{}, eos{};
        std::size_t bytes{};
        auto reader = session.NewReaderAt(0, reachable);
        if (!reachable || !reader.Read(data.data(), capacity / 2, bytes, eos, 0) ||
            bytes != capacity / 2) return false;
        session.NotePayloadSent(bytes, capacity);
        if (session.SentThrough(capacity)) return false;
        session.NotePayloadSent(0, bytes);
    }
    // A committed renderer disappeared. Once its reconnect grace expires the
    // producer must report the loss instead of growing a queue without a peer.
    return !session.Append(data.data(), capacity, false) && session.CapacityBytes() == capacity;
}

bool Replay(Order order) {
    struct Handoff {
        std::atomic<void*> unit{};
        std::atomic<int> calls{};
        bool retry{};
    } handoff;
    handoff.retry = order == Order::SeekRetry;
    AudioCoreRuntimeCallbacks cb{};
    cb.context = &handoff;
    cb.prepareNativeGraphHandoff = [](void* ctx, void* unit) noexcept -> HRESULT {
        auto& state = *static_cast<Handoff*>(ctx);
        if (++state.calls == 1 && state.retry) return E_UNEXPECTED;
        state.unit.store(unit);
        return E_ABORT; // Activation reached. Never contact a real renderer.
    };
    cb.prepareNativeHandoff = [](void*, void*) noexcept -> HRESULT { return E_ABORT; };
    auto core = std::make_unique<AudioCoreRuntime>();
    if (!core->Start(cb)) return false;
    core->SetOutputTarget(order == Order::LegacyRaat ? AudioSinkKind::Raat : AudioSinkKind::Dlna,
                          {}, 1000);
    core->SetUiEnabled(true);
    auto cookie = [&] {
        core->OnConverterSourcePrecision(&decoder, 24, 44100, 2);
        core->OnConverterCreated(&decoder, alac, pcm, 5, true);
    };
    core->OnAudioUnitInitialized(&parent, nullptr, 44100, 2, 0, 1);
    const bool legacy = order == Order::Legacy || order == Order::LegacyRaat;
    if (legacy) cookie();
    if (order == Order::SplitCookie) core->OnConverterSourcePrecision(&decoder, 24, 44100, 2);
    core->OnAudioUnitInitialized(&child, nullptr, 44100, 2, 0, 0);
    if (order == Order::BeforeStart) cookie();
    core->OnAudioUnitStarted(&parent);
    core->OnNativeClientStarted(&client, S_OK);
    if (order == Order::Stopped) core->OnAudioUnitStopped(&parent);
    if (order == Order::NativeStopped) core->OnNativeClientStopped(&client, S_OK);
    if (order == Order::Uninitialized) core->OnAudioUnitUninitialized(&child);
    if (order == Order::SplitCookie) {
        core->OnConverterCreated(&decoder, alac, pcm, 5, true);
    } else if (order == Order::Disposed) {
        core->OnConverterSourcePrecision(&decoder, 24, 44100, 2);
        core->OnConverterDisposed(&decoder);
        core->OnConverterCreated(&decoder, alac, pcm, 5, true);
        return !core->BoundConverter() && !handoff.unit.load();
    } else if (!legacy && order != Order::BeforeStart) {
        auto qlac = alac;
        qlac.formatId = 0x716C6163;
        core->OnConverterCreated(&probe, qlac, pcm, 4);
        if (core->BoundConverter()) return false;
        core->OnConverterDisposed(&probe);
        auto other = pcm;
        other.sampleRate = 48000;
        core->OnConverterSourcePrecision(&probe, 16, 48000, 2);
        core->OnConverterCreated(&probe, alac, other, 4, true);
        if (core->BoundConverter()) return false;
        core->OnConverterDisposed(&probe);
        cookie();
    }
    if (order == Order::Stopped || order == Order::NativeStopped || order == Order::Uninitialized)
        return !core->BoundConverter() && !handoff.unit.load();
    if (handoff.retry) {
        core->OnTransportSeekBegin(1);
        core->OnTransportSeekBegin(2);
        core->OnTransportSeekCommit(1);
        core->OnTransportSeekCommit(2);
    }
    if (!core->IsConverterBound(&decoder)) return false;
    core->OnConverterCreated(&nextDecoder, alac, pcm, 6, true);
    if (!core->IsConverterBound(&decoder) || core->IsConverterBound(&nextDecoder)) return false;
    float channel[1024]{};
    ApplePcmBufferView channels[]{{1, sizeof(channel), channel}, {1, sizeof(channel), channel}};
    // E_ABORT retires the converter immediately. Stop feeding it once the
    // expected handoff fires, even if the worker runs between two fills.
    for (int i = 0; i < 200 && !handoff.unit.load(); ++i) {
        if (core->IsConverterBound(&decoder)) core->OnPcmOutput(&decoder, pcm, {2, channels}, 1024);
        Sleep(10);
    }
    return handoff.unit.load() == &parent && handoff.calls == (handoff.retry ? 2 : 1);
}
} // namespace

int main() {
    int failures = !DisconnectedPull();
    std::printf("%s disconnected pull\n", failures ? "FAIL" : "PASS");
    for (auto order : {Order::Legacy, Order::Late, Order::BeforeStart,
                       Order::Stopped, Order::Uninitialized, Order::NativeStopped,
                       Order::SplitCookie, Order::LegacyRaat, Order::Disposed, Order::SeekRetry}) {
        const char* names[]{"legacy", "late cookie", "before start", "parent stop",
                            "uninitialize", "native stop", "init during cookie refresh",
                            "legacy RAAT", "disposed cookie", "rapid seek and transient handoff"};
        const bool ok = Replay(order);
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", names[static_cast<int>(order)]);
        failures += !ok;
    }
    return failures;
}
