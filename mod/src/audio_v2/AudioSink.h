#pragma once

#include "IntegerPcmSource.h"
#include "PcmTypes.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <string>

namespace ammod::audio_v2 {

enum class AudioSinkKind : std::uint8_t {
    Wasapi = 0,
    Dlna = 1,
    // Native ASIO driver, bypassing the Windows audio engine entirely. The
    // driver is chosen by CLSID and follows the track's sample rate.
    Asio = 2,
    // "HiFi player" mode: a separate am-exclusive-audiohost.exe owns the
    // endpoint and drains a shared-memory ring. The hook only moves PCM.
    Remote = 3,
    // Roon RAAT endpoint. RaatSink drives the session in-process; the
    // renderer's DAC owns the clock and the sender only feeds PCM.
    Raat = 4,
};

enum class AudioSinkState : std::uint8_t {
    Closed,
    Open,
    Running,
    Faulted,
};

// How the DLNA stream is shaped on the wire. Both shapes are *file* shaped:
// a declared Content-Length plus byte ranges, because that is the only thing
// every renderer tested here accepts. They differ only in the container.
enum class DlnaStreamShape : std::uint8_t {
    // RIFF/WAVE with a declared length, Accept-Ranges and 206 replies.
    WavFile = 0,
    // FLAC with a declared length. Verbatim subframes give every frame an
    // identical size, so the total byte count is computable before the first
    // sample exists. No compression (bandwidth within 1% of WAV), but it plays
    // on renderers that refuse WAV while still demanding a known length.
    FlacFile = 1,
    // Close-delimited live FLAC: a real FLAC stream (STREAMINFO declares
    // total_samples = 0, frames emitted as PCM arrives) served with neither
    // Content-Length nor Transfer-Encoding. The connection's clean close is the
    // end-of-item signal, so the renderer's playlist can still auto-advance
    // across a stable per-session URL. This is the shape foo_out_upnp and
    // AirConnect prefer for realtime PCM; the file shapes remain available as
    // per-device fallbacks.
    FlacLive = 2,
};

// True when the wire body is a RIFF/WAVE container.
inline bool DlnaStreamShapeUsesWavContainer(DlnaStreamShape shape) noexcept {
    return shape == DlnaStreamShape::WavFile;
}

// True when the wire body is FLAC (file-shaped or live).
inline bool DlnaStreamShapeUsesFlac(DlnaStreamShape shape) noexcept {
    return shape == DlnaStreamShape::FlacFile || shape == DlnaStreamShape::FlacLive;
}

// True when the wire body declares a finite, range-addressable entity.
inline bool DlnaStreamShapeIsFile(DlnaStreamShape shape) noexcept {
    return shape == DlnaStreamShape::WavFile || shape == DlnaStreamShape::FlacFile;
}

inline const wchar_t* DlnaStreamShapeName(DlnaStreamShape shape) noexcept {
    switch (shape) {
    case DlnaStreamShape::FlacFile: return L"flac-file";
    case DlnaStreamShape::FlacLive: return L"live";
    case DlnaStreamShape::WavFile:
    default: return L"wav";
    }
}

inline DlnaStreamShape DlnaStreamShapeFromText(const wchar_t* text) noexcept {
    if (text && _wcsicmp(text, L"live") == 0) {
        return DlnaStreamShape::FlacLive;
    }
    if (text && (_wcsicmp(text, L"flac-file") == 0 || _wcsicmp(text, L"flac") == 0)) {
        return DlnaStreamShape::FlacFile;
    }
    return DlnaStreamShape::WavFile;
}

// Lifecycle notifications are diagnostic-only. They are invoked on the thread
// that performs the corresponding sink operation.
enum class AudioSinkLifecycleEvent : std::uint8_t {
    OpenEnter,
    OpenExit,
    InitializeEnter,
    InitializeExit,
    StartEnter,
    StartExit,
    StopEnter,
    StopExit,
    CloseEnter,
    CloseExit,
    // ASIO-only diagnostics. The generic sinks never emit these.
    AsioDriverLoad,
    AsioSampleRate,
    AsioBufferSize,
    AsioBuffersCreated,
    AsioStarted,
    AsioStopped,
    AsioBuffersDisposed,
};

using AudioSinkLifecycleCallback = void (*)(
    void* context, AudioSinkLifecycleEvent event, HRESULT result) noexcept;

// The focused DLNA/OpenHome target selected by the user. Service URLs are
// filled by the broker (SSDP + description) or fetched from Location by the
// control client when a field is empty.
struct DlnaTarget final {
    std::wstring udn;
    std::wstring friendlyName;
    std::wstring location;
    std::wstring avTransportControl;
    std::wstring renderingControl;
    std::wstring connectionManager;
    std::wstring openHomePlaylist;
    std::wstring openHomeTransport;
    std::wstring openHomeTime;
    std::wstring openHomeVolume;
    std::wstring openHomeInfo;
    // Songcast path: the Receiver service the sink drives with SetSender/Play
    // and the Product service used to select the Receiver source. Empty when
    // the device does not implement them.
    std::wstring openHomeReceiver;
    std::wstring openHomeProduct;
    bool openHome{};
    bool avTransport{};
    bool nextUri{};
    bool seek{};
    bool volume{};
};

// Roon RAAT endpoint selected from the [roon] ini section. deviceId is the
// stable SOOD identity; address/controlPort are a cache re-resolved through
// SOOD on every session because the renderer moves its control port.
struct RaatTarget final {
    std::wstring deviceId;
    std::wstring friendlyName;
    std::wstring address;
    std::wstring raatVersion;
    std::uint16_t controlPort{};
};

// The software terminal consumes one 10 ms quantum per tick. While Android
// is preparing a real file GET, the producer can request a short read-ahead.
// The lease expires even if the encoder, network or control request stalls.
struct DlnaStartupClock final {
    static constexpr std::uint32_t kPeriodMs = 2;
    static constexpr std::uint32_t kRecoveryPeriodMs = 12;
    static constexpr std::uint32_t kWindowMs = 5500;
    static constexpr std::uint32_t kSeekWindowMs = 750;
    std::atomic<std::uint64_t> until{};
    std::atomic<std::uint64_t> recoverUntil{};
    std::atomic<bool> queueHigh{};
    bool Recovering() const noexcept {
        const auto deadline = recoverUntil.load(std::memory_order_acquire);
        return deadline && GetTickCount64() < deadline;
    }
    void Recover(bool enable) noexcept {
        recoverUntil.store(enable ? GetTickCount64() + 60 : 0, std::memory_order_release);
    }
    bool Active() const noexcept {
        const auto deadline = until.load(std::memory_order_acquire);
        return deadline && GetTickCount64() < deadline;
    }
    void Request(bool enable) noexcept {
        until.store(enable ? GetTickCount64() + 50 : 0, std::memory_order_release);
    }
};

constexpr std::uint32_t DlnaRemainingDurationMs(std::uint32_t durationMs,
                                                std::uint32_t positionMs) noexcept {
    return positionMs < durationMs ? durationMs - positionMs : 0u;
}

constexpr std::uint64_t DlnaRemainingFrames(std::uint32_t durationMs,
                                            std::uint32_t positionMs,
                                            std::uint32_t sampleRate) noexcept {
    const auto durationFrames = static_cast<std::uint64_t>(durationMs) * sampleRate / 1000u;
    const auto positionFrames = static_cast<std::uint64_t>(std::min(positionMs, durationMs)) *
        sampleRate / 1000u;
    return durationFrames - positionFrames;
}

constexpr std::uint32_t DlnaStartupWindowMs(bool seekRestart) noexcept {
    return seekRestart ? DlnaStartupClock::kSeekWindowMs : DlnaStartupClock::kWindowMs;
}

// Sink-facing open parameters. WasapiExclusiveSink maps these onto its
// existing WasapiSinkConfig without changing any of its behavior.
struct AudioSinkOpenParams final {
    PcmFormat format{};
    std::array<PcmFormat, kMaxFormatCandidates> formatCandidates{};
    std::uint32_t formatCandidateCount{};
    std::wstring endpointId;
    // ASIO driver selected in the panel, as a "{....}" CLSID string. Empty
    // means no driver was chosen; Open then fails instead of silently picking
    // a hardcoded device.
    std::wstring asioDriverClsid;
    std::wstring asioDriverName;
    std::uint32_t periodFrames{};
    std::uint32_t alignmentRetries{2};
    bool allowResampling{};
    bool primeWithSilence{};
    HANDLE sourceReadyEvent{};
    void* lifecycleContext{};
    AudioSinkLifecycleCallback onLifecycle{};
    std::uint32_t streamBufferMs{1500};
    // Declared entity length for the file shapes, in seconds. 0 means "derive
    // it from the ini / SMTC the way production does".
    std::uint32_t streamSeconds{};
    DlnaStreamShape streamShape{DlnaStreamShape::WavFile};
    DlnaStartupClock* dlnaStartupClock{}; // coordinator-owned, producer only
    std::uint32_t openHomeAfterId{}; // exact natural successor on the same renderer
    std::uint32_t initialPositionMs{}; // absolute Apple position for a seek restart
    std::uint64_t seekCommitTick{};
    bool seekRestart{};
    DlnaTarget dlna{};
    RaatTarget raat{};
};

// The single active output. Exactly one of these paths is live at any time:
// WASAPI endpoint, ASIO driver, or a DLNA/OpenHome renderer. The UI persists
// this profile and the broker relays it over IPC; the runtime compares the
// whole struct so changing just the local device also triggers a rebind.
struct OutputProfile final {
    AudioSinkKind kind{AudioSinkKind::Wasapi};
    DlnaTarget dlna{};
    RaatTarget raat{};
    // Empty means "follow whatever endpoint Apple Music opened".
    std::wstring wasapiDeviceId;
    // ASIO driver CLSID in "{....}" form; only meaningful for kind == Asio.
    std::wstring asioDriverClsid;
    std::wstring asioDriverName;
    std::uint32_t streamBufferMs{1500};

    bool SameAs(const OutputProfile& other) const noexcept {
        return kind == other.kind &&
               dlna.udn == other.dlna.udn &&
               dlna.friendlyName == other.dlna.friendlyName &&
               dlna.location == other.dlna.location &&
               raat.deviceId == other.raat.deviceId &&
               raat.address == other.raat.address &&
               raat.controlPort == other.raat.controlPort &&
               wasapiDeviceId == other.wasapiDeviceId &&
               asioDriverClsid == other.asioDriverClsid &&
               asioDriverName == other.asioDriverName &&
               streamBufferMs == other.streamBufferMs;
    }
};

// The shortest DLNA preset can start pulling as soon as a small burst is
// available. Longer presets retain the cold-start reserve for strict devices.
inline constexpr std::uint32_t DlnaStartupMs(std::uint32_t bufferMs) noexcept {
    return bufferMs <= 1000u ? 100u : bufferMs;
}

// Generic sink diagnostics. The first block intentionally preserves the names
// used by the existing WASAPI diagnostics so hook logging keeps its shape.
struct AudioSinkStats final {
    AudioSinkKind kind{AudioSinkKind::Wasapi};
    AudioSinkState state{AudioSinkState::Closed};
    std::uint64_t submittedFrames{};
    std::uint64_t submittedBuffers{};
    std::uint64_t controlledSilenceFrames{};
    std::uint64_t sourceWaits{};
    std::uint64_t underruns{};
    std::uint64_t getBufferFailures{};
    std::uint64_t releaseBufferFailures{};
    HRESULT lastError{S_OK};
    std::uint64_t clockPosition{};
    std::uint64_t clockTarget{};
    std::uint64_t clockFrequency{};
    std::uint64_t drainElapsedMs{};
    HRESULT clockReadResult{S_OK};
    std::uint64_t clientStarts{};
    std::uint64_t startsBeforeFirstBuffer{};
    // DLNA-specific counters.
    std::uint64_t bytesServed{};
    std::uint64_t bufferedFrames{};
    std::uint64_t droppedFrames{};
    std::uint64_t controlFailures{};
    std::uint64_t transportRestarts{};
};

// Existing code and the hardware drain probe refer to the WASAPI names.
using WasapiSinkState = AudioSinkState;
using WasapiSinkStats = AudioSinkStats;
using WasapiSinkLifecycleEvent = AudioSinkLifecycleEvent;
using WasapiSinkLifecycleCallback = AudioSinkLifecycleCallback;

// A playback endpoint. Implementations must never block the decoder callback:
// Start/Pause/Stop/Close run on the coordinator worker; the render/network
// threads they own are strictly internal.
class IAudioSink {
public:
    virtual ~IAudioSink() = default;

    virtual AudioSinkKind Kind() const noexcept = 0;
    virtual HRESULT Open(const AudioSinkOpenParams& params) noexcept = 0;
    virtual HRESULT Start(IIntegerPcmSource& source) noexcept = 0;
    virtual void Pause() noexcept = 0;
    virtual void Stop() noexcept = 0;
    virtual void Close() noexcept = 0;

    virtual AudioSinkState State() const noexcept = 0;
    virtual AudioSinkStats Stats() const noexcept = 0;
    virtual const PcmFormat& Format() const noexcept = 0;
    virtual std::uint32_t BufferFrames() const noexcept = 0;

    // Source frames queued downstream of the coordinator, including unsent
    // file-shaped DLNA audio. Device-internal buffering is not observable here.
    virtual std::size_t BufferedFrames() const noexcept { return 0; }

    virtual bool WaitingForSource() const noexcept = 0;
    virtual bool EndOfStreamSubmitted() const noexcept = 0;
    virtual bool EndOfStreamComplete() const noexcept = 0;
    virtual void SetResumeBlocked(bool blocked) noexcept = 0;
    // Only the DLNA live diagnostic tail delay uses this. Other outputs have
    // no such wait, so their default remains a no-op.
    virtual void CancelNaturalEndOfStreamDelayForSuccessor() noexcept {}
    virtual void NotifyNextTrack() noexcept {}

    // Hardware volume synchronization (0.0f - 1.0f).
    // Default no-ops preserve backward compatibility for sinks without volume control.
    virtual void SetVolume(float volume) noexcept {}
    virtual void SetMute(bool mute) noexcept {}
    virtual bool SupportsHardwareVolume() const noexcept { return false; }
};

} // namespace ammod::audio_v2
